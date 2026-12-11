"""Nikon Coolscan command layer.

A Python port of the USB command flow in SANE's coolscan3 backend
(backend/coolscan3.c, (C) 2007-08 Tower Technologies / Alessandro Zummo,
based on coolscan2.c by Andras Major, Ariel Garcia and Giuseppe Sacco),
licensed under the GNU GPL version 2. This file is therefore GPL-2.0 too.

The scanner speaks SCSI-style commands wrapped in a simple USB framing:

    1. host writes the CDB (6 or 10 bytes) to the bulk OUT endpoint
    2. host writes 0xD0 and reads one "phase" byte
       (1 = status, 2 = data out, 3 = data in, 4 = busy)
    3. host writes or reads the data phase, if any
    4. host reads 8 status bytes: [1]&0x0f sense key, [2] ASC, [3] ASCQ, [4] info
"""

from __future__ import annotations

import enum
import logging
import math
import time
from dataclasses import dataclass, field

from .transport import Transport

log = logging.getLogger("coolscan.proto")


class Phase(enum.IntEnum):
    NONE = 0
    STATUS = 1
    OUT = 2
    IN = 3
    BUSY = 4


class Status(enum.IntFlag):
    READY = 0
    BUSY = 1
    NO_DOCS = 2
    PROCESSING = 4
    ERROR = 8
    REISSUE = 16


class ScanType(enum.Enum):
    NORMAL = 0x01
    AE = 0x20
    AE_WB = 0x40


# colour codes used by the scanner: R, G, B, infrared
COLOR_CODES = (1, 2, 3, 9)

CDB_LEN = {
    0x00: 6, 0x12: 6, 0x15: 6, 0x16: 6, 0x17: 6, 0x1A: 6, 0x1B: 6,
    0x1C: 6, 0x1D: 6, 0xC0: 6, 0xC1: 6,
    0x24: 10, 0x25: 10, 0x28: 10, 0x2A: 10, 0xE0: 10, 0xE1: 10,
}

MODELS = {
    "COOLSCANIII": "LS30",
    "LS-40 ED": "LS40",
    "LS-50 ED": "LS50",
    "LS-2000": "LS2000",
    "LS-4000 ED": "LS4000",
    "LS-5000 ED": "LS5000",
    "LS-8000 ED": "LS8000",
}

KNOWN_SENSE = {
    (0x02, 0x04): "not ready / processing",
    (0x02, 0x3A): "no film / no adapter loaded",
    (0x05, 0x20): "invalid command opcode",
    (0x05, 0x24): "invalid field in CDB",
    (0x05, 0x26): "invalid field in parameter list",
    (0x06, 0x29): "power on / reset occurred",
    (0x06, 0x2A): "parameters changed",
}


class CoolscanError(RuntimeError):
    def __init__(self, msg: str, sense: tuple[int, int, int, int] | None = None):
        if sense is not None:
            k, asc, ascq, info = sense
            desc = KNOWN_SENSE.get((k, asc), "")
            msg = f"{msg} [sense {k:02x}-{asc:02x}-{ascq:02x}-{info:02x}{' ' + desc if desc else ''}]"
        super().__init__(msg)
        self.sense = sense


class NoFilmError(CoolscanError):
    pass


def b(text: str) -> bytes:
    return bytes.fromhex(text)


def be16(v: int) -> bytes:
    return int(v & 0xFFFF).to_bytes(2, "big")


def be32(v: int) -> bytes:
    return int(v & 0xFFFFFFFF).to_bytes(4, "big")


def be24(v: int) -> bytes:
    return int(v & 0xFFFFFF).to_bytes(3, "big")


@dataclass
class DeviceInfo:
    vendor: str = ""
    product: str = ""
    revision: str = ""
    model: str = "unknown"
    maxbits: int = 8
    resx_optical: int = 0
    resx_max: int = 0
    resx_min: int = 0
    resy_optical: int = 0
    resy_max: int = 0
    resy_min: int = 0
    boundaryx: int = 0
    boundaryy: int = 0
    focus_min: int = 0
    focus_max: int = 0
    n_frames: int = 1
    frame_offset: int = 0
    raw_c1: bytes = b""

    @property
    def unit_dpi(self) -> int:
        return self.resx_max

    @property
    def unit_mm(self) -> float:
        return 25.4 / self.unit_dpi if self.unit_dpi else 0.0

    def resolutions(self) -> list[int]:
        if not self.resx_min:
            return []
        n = math.floor(self.resx_max / self.resx_min)
        return [self.resx_max // p for p in range(1, n + 1)]


@dataclass
class ScanSettings:
    preview: bool = False
    negative: bool = False
    infrared: bool = False
    samples_per_scan: int = 1
    depth: int = 8  # requested bits; preview forces 8
    resolution: int | None = None  # dpi, None = max
    preview_resolution: int | None = None  # None = max/10
    frame: int = 1
    subframe_mm: float = 0.0
    xmin: int | None = None
    xmax: int | None = None
    ymin: int | None = None
    ymax: int | None = None
    autofocus: bool = False
    focus: int | None = None
    ae: bool = False
    aewb: bool = False
    exposure: float = 1.0
    exposure_rgb: tuple[float, float, float] = (1200.0, 1200.0, 1000.0)
    lut: list[list[int]] | None = None  # optional per-colour LUTs


@dataclass
class Geometry:
    real_depth: int
    bytes_per_pixel: int
    shift_bits: int
    real_resx: int
    real_resy: int
    pitchx: int
    pitchy: int
    xoffset: int
    yoffset: int
    width: int  # logical (pixels)
    height: int  # logical (lines)
    real_width: int  # device units
    real_height: int
    odd_padding: int
    n_colors: int
    focusx: int
    focusy: int
    exposure: dict = field(default_factory=dict)  # colour code -> 10 ns units

    @property
    def line_bytes_out(self) -> int:
        return self.n_colors * self.width * self.bytes_per_pixel

    @property
    def line_bytes_in(self) -> int:
        return self.line_bytes_out + self.n_colors * self.odd_padding


class Coolscan:
    def __init__(self, transport: Transport, ready_timeout_s: int = 120, poll_s: float = 1.0):
        self.t = transport
        self.info = DeviceInfo()
        self.status = Status.READY
        self.sense = (0, 0, 0, 0)
        self.ready_timeout_s = ready_timeout_s
        self.poll_s = poll_s
        self.focus = 0
        self._scanning = False
        self._reserved = False

    # ------------------------------------------------------------------ low level
    def _phase_check(self) -> int:
        self.t.write(b"\xd0")
        r = self.t.read(1)
        if len(r) != 1:
            raise CoolscanError(f"phase check returned {len(r)} bytes")
        return r[0]

    def _parse_sense(self, key: int, asc: int, ascq: int, info: int) -> bool:
        """Update self.status; return True if OK, False if an error status."""
        self.sense = (key, asc, ascq, info)
        code = (key << 24) | (asc << 16) | (ascq << 8) | info
        ok = True
        if key == 0x00:
            self.status = Status.READY
        elif key == 0x02:
            if asc == 0x04:
                self.status = Status.PROCESSING
            elif asc == 0x3A:
                self.status = Status.NO_DOCS
            else:
                self.status = Status.ERROR
                ok = False
        elif key == 0x09:
            if code in (0x09800600, 0x09800601):
                self.status = Status.REISSUE
        else:
            self.status = Status.ERROR
            ok = False
        if key:
            log.debug("sense %02x-%02x-%02x-%02x -> %s", key, asc, ascq, info, self.status.name if self.status else "READY")
        return ok

    def issue(self, cdb: bytes, data_out: bytes = b"", n_in: int = 0, *, check: bool = True) -> bytes:
        """Send one command through the USB framing; return data-in bytes."""
        op = cdb[0]
        expected = CDB_LEN.get(op)
        if expected is None or len(cdb) != expected:
            raise ValueError(f"bad CDB for opcode 0x{op:02x}: {cdb.hex(' ')}")
        if data_out and n_in:
            raise ValueError("both data in and data out requested")
        log.debug("CMD %s%s%s", cdb.hex(" "), f" +{len(data_out)} out" if data_out else "", f" <-{n_in} in" if n_in else "")

        self.status = Status.READY
        self.t.write(cdb)
        phase = self._phase_check()
        data_in = b""
        status_only = False
        n_data = len(data_out) or n_in
        if phase == Phase.OUT:
            if not data_out:
                raise CoolscanError(f"unexpected data-out phase for opcode 0x{op:02x}")
            self.t.write(data_out)
        elif phase == Phase.IN:
            if not n_in:
                raise CoolscanError(f"unexpected data-in phase for opcode 0x{op:02x}")
            data_in = self.t.read(n_in)
            if len(data_in) != n_in:
                log.warning("short data-in for 0x%02x: %d of %d bytes", op, len(data_in), n_in)
        elif phase == Phase.NONE:
            raise CoolscanError(f"scanner did not accept command 0x{op:02x} (phase 0)")
        else:
            if n_data:
                log.debug("non-data phase %d but %d data bytes expected", phase, n_data)
                status_only = True

        st = self.t.read(8)
        if len(st) != 8:
            raise CoolscanError(f"expected 8 status bytes, got {len(st)}")
        ok = self._parse_sense(st[1] & 0x0F, st[2], st[3], st[4])
        if check and (not ok or status_only):
            raise CoolscanError(f"command 0x{op:02x} failed", self.sense)
        return data_in

    def scanner_ready(self, flags: Status = Status.READY) -> Status:
        """TEST UNIT READY until every status bit not in `flags` is clear.

        Returns every status seen while waiting (OR-ed together), so callers can
        notice a transient report such as "no film" that the scanner gives once
        and then clears.
        """
        seen = Status.READY
        retry = 3
        start = time.monotonic()
        first = True
        while True:
            if not first:
                time.sleep(self.poll_s)
            first = False
            try:
                self.issue(b"\x00" * 6)
            except CoolscanError:
                retry -= 1
                if retry < 0:
                    raise
            seen |= self.status
            if not (self.status & ~flags):
                return seen
            if time.monotonic() - start > self.ready_timeout_s:
                raise CoolscanError("timed out waiting for scanner to become ready", self.sense)

    # ------------------------------------------------------------------ identification
    def inquiry(self) -> DeviceInfo:
        self.scanner_ready(Status.NO_DOCS)
        r = self.issue(b("12 00 00 00 24 00"), n_in=36)
        self.info.vendor = r[8:16].decode("ascii", "replace").strip()
        self.info.product = r[16:32].decode("ascii", "replace").strip()
        self.info.revision = r[32:36].decode("ascii", "replace").strip()
        self.info.model = MODELS.get(self.info.product, "unknown")
        log.info("Scanner: %s %s rev %s (%s)", self.info.vendor, self.info.product, self.info.revision, self.info.model)
        return self.info

    def page_inquiry(self, page: int) -> bytes:
        self.scanner_ready(Status.NO_DOCS)
        r = self.issue(bytes([0x12, 0x01, page, 0x00, 0x04, 0x00]), n_in=4)
        n = r[3] + 4
        self.scanner_ready(Status.NO_DOCS)
        return self.issue(bytes([0x12, 0x01, page, 0x00, n, 0x00]), n_in=n)

    def full_inquiry(self) -> DeviceInfo:
        r = self.page_inquiry(0xC1)
        i = self.info
        i.raw_c1 = r
        i.maxbits = r[82]
        if i.model == "LS30":
            i.maxbits = 10
        w = lambda o: (r[o] << 8) | r[o + 1]
        l = lambda o: (w(o) << 16) | w(o + 2)
        i.resx_optical, i.resx_max, i.resx_min = w(18), w(20), w(22)
        i.boundaryx = l(36)
        i.resy_optical, i.resy_max, i.resy_min = w(40), w(42), w(44)
        i.boundaryy = l(58)
        i.focus_min, i.focus_max = w(76), w(78)
        i.n_frames = r[75]
        i.frame_offset = int(i.resy_max * 1.5 + 1)  # SANE: "works for LS-30, maybe not for others"
        return i

    def mode_select(self) -> None:
        self.scanner_ready(Status.NO_DOCS)
        data = b("00 00 00 08 00 00 00 00 00 00 00 01 03 06 00 00") + be16(self.info.unit_dpi) + b("00 00")
        self.issue(b("15 10 00 00 14 00"), data)

    def reserve_unit(self) -> None:
        self.issue(b("16 00 00 00 00 00"))
        self._reserved = True

    def release_unit(self) -> None:
        self.issue(b("17 00 00 00 00 00"))
        self._reserved = False

    def open(self) -> DeviceInfo:
        """Identify the scanner and prepare it, like sane_open()."""
        self.inquiry()
        if self.info.model == "unknown":
            raise CoolscanError(f"unsupported scanner product string {self.info.product!r}")
        self.full_inquiry()
        self.mode_select()
        self.reserve_unit()
        return self.info

    def close(self) -> None:
        try:
            if self._scanning:
                self.cancel()
            if self._reserved:
                self.release_unit()
        except Exception as e:  # best effort
            log.warning("error while releasing scanner: %s", e)
        self.t.close()

    def film_present(self) -> bool:
        self.scanner_ready(Status.NO_DOCS)
        return not (self.status & Status.NO_DOCS)

    # ------------------------------------------------------------------ mechanics
    def execute(self) -> None:
        self.scanner_ready(Status.NO_DOCS)
        self.issue(b("c1 00 00 00 00 00"))

    def _vendor_e0(self, sub: int) -> None:
        self.scanner_ready(Status.NO_DOCS)
        self.issue(bytes([0xE0, 0x00, sub, 0, 0, 0, 0, 0, 0x0D, 0x00]), bytes(13))
        self.execute()

    def load(self) -> None:
        """Load film (strip adapter / feeder) and wait until it is ready to scan."""
        self._vendor_e0(0xD1)
        self.scanner_ready()

    def eject(self) -> None:
        """Eject the film and wait for the mechanics to finish.

        Once the film is out the scanner reports "no film" (02-3A-00-01 on a real
        LS-40 + SA-21, 2026-12-09), so that counts as done, not as an error.
        """
        self._vendor_e0(0xD0)
        self.scanner_ready(Status.NO_DOCS)

    def reset(self) -> None:
        """Reset the mechanics and wait; "no film" is fine (nothing loaded)."""
        self._vendor_e0(0x80)
        self.scanner_ready(Status.NO_DOCS)

    def set_focus(self, focus: int) -> None:
        self.scanner_ready(Status.READY)
        self.issue(b("e0 00 c1 00 00 00 00 00 09 00"), b"\x00" + be32(focus) + bytes(4))
        self.execute()
        self.focus = focus

    def read_focus(self) -> int:
        self.scanner_ready(Status.READY)
        r = self.issue(b("e1 00 c1 00 00 00 00 00 0d 00"), n_in=13)
        self.focus = (r[1] << 24) | (r[2] << 16) | (r[3] << 8) | r[4]
        log.debug("focus position: %d", self.focus)
        return self.focus

    def autofocus(self, x: int, y: int) -> int:
        self.read_focus()
        self.scanner_ready(Status.READY)
        self.issue(b("e0 00 a0 00 00 00 00 00 09 00"), b"\x00" + be32(x) + be32(y))
        self.execute()
        return self.read_focus()

    # ------------------------------------------------------------------ geometry
    def geometry(self, s: ScanSettings) -> Geometry:
        i = self.info
        real_depth = 8 if s.preview else s.depth
        if real_depth > i.maxbits:
            raise ValueError(f"depth {real_depth} exceeds scanner maximum {i.maxbits}")
        bpp = 2 if real_depth > 8 else 1
        shift = 8 * bpp - real_depth

        if s.preview:
            res = s.preview_resolution or max(i.resx_max // 10, i.resx_min)
            resx = resy = res
        else:
            resx = resy = s.resolution or i.resx_max
        pitchx = max(1, i.resx_max // resx)
        pitchy = max(1, i.resy_max // resy)
        real_resx = i.resx_max // pitchx
        real_resy = i.resy_max // pitchy

        xmin = 0 if s.xmin is None else s.xmin
        xmax = i.boundaryx - 1 if s.xmax is None else s.xmax
        ymin = 0 if s.ymin is None else s.ymin
        ymax = i.boundaryy - 1 if s.ymax is None else s.ymax
        xmin, xmax = sorted((xmin, xmax))
        ymin, ymax = sorted((ymin, ymax))

        sub = int(s.subframe_mm / i.unit_mm) if s.subframe_mm else 0
        xoff = xmin
        yoff = ymin + (s.frame - 1) * i.frame_offset + sub
        width = (xmax - xmin + 1) // pitchx
        height = (ymax - ymin + 1) // pitchy
        rw, rh = width * pitchx, height * pitchy

        odd = 1 if (bpp == 1 and (width & 1) and i.model not in ("LS30", "LS2000")) else 0
        infrared = s.infrared and not s.preview
        n_colors = 4 if infrared else 3

        exp = {}
        for code, e in zip(COLOR_CODES[:3], s.exposure_rgb):
            exp[code] = max(1, int(s.exposure * e * 100.0))

        return Geometry(
            real_depth=real_depth, bytes_per_pixel=bpp, shift_bits=shift,
            real_resx=real_resx, real_resy=real_resy, pitchx=pitchx, pitchy=pitchy,
            xoffset=xoff, yoffset=yoff, width=width, height=height,
            real_width=rw, real_height=rh, odd_padding=odd, n_colors=n_colors,
            focusx=xoff + rw // 2, focusy=yoff + rh // 2, exposure=exp,
        )

    # ------------------------------------------------------------------ scan setup
    def set_boundary(self, s: ScanSettings) -> None:
        i = self.info
        self.scanner_ready(Status.READY)
        n = 4 + i.n_frames * 16
        cdb = b("2a 00 88 00 00 03") + be24(n) + b"\x00"
        sub = int(s.subframe_mm / i.unit_mm) if s.subframe_mm else 0
        data = be16(n) + bytes([i.n_frames, i.n_frames])
        for k in range(i.n_frames):
            # A negative start (frame 1 with a negative --frame-shift) is rejected by
            # the real LS-40 with 05-26-00 (2026-12-10), so clamp it at the strip start.
            start = max(0, i.frame_offset * k + sub)
            data += be32(start) + be32(0) + be32(start + i.frame_offset - 1) + be32(i.boundaryx - 1)
        self.issue(cdb, data)

    def send_lut(self, g: Geometry, s: ScanSettings) -> None:
        n_lut = 1 << self.info.maxbits
        for c in range(g.n_colors):
            lut = s.lut[c] if (s.lut and c < len(s.lut)) else range(n_lut)
            data = b"".join(be16(v) for v in lut)
            if len(data) != 2 * n_lut:
                raise ValueError("LUT has wrong length")
            cdb = b("2a 00 03 00") + bytes([COLOR_CODES[c], 0x01]) + be24(2 * n_lut) + b"\x00"
            self.issue(cdb, data)

    def set_window(self, g: Geometry, s: ScanSettings, kind: ScanType) -> None:
        if self.info.model in ("LS40", "LS4000", "LS50", "LS5000"):
            cdb = b("24 00 00 00 00 00 00 00 3a 80")
        else:
            cdb = b("24 00 00 00 00 00 00 00 3a 00")
        for c in range(g.n_colors):
            self.scanner_ready(Status.READY)
            code = COLOR_CODES[c]
            d = bytearray(b("00 00 00 00 00 00 00 32"))
            d += bytes([code, 0x00])
            d += be16(g.real_resx) + be16(g.real_resy)
            d += be32(g.xoffset) + be32(g.yoffset) + be32(g.real_width) + be32(g.real_height)
            d += bytes([0x00, 0x00, 0x00, 0x05, g.real_depth])
            d += bytes(13)
            d += bytes([((s.samples_per_scan - 1) << 4) & 0xFF])
            d += bytes([0x80 | (0 if s.negative else 1)])
            d += bytes([kind.value])
            d += bytes([0x02 if s.samples_per_scan == 1 else 0x10])
            d += bytes([0x02, 0xFF])
            d += bytes(4) if c == 3 else be32(g.exposure[code])
            assert len(d) == 0x3A, len(d)
            self.issue(cdb, bytes(d))

    def get_exposure(self, g: Geometry) -> dict:
        # Only R, G, B: the LS-40 rejects GET WINDOW for the infrared channel
        # (sense 05-24, invalid field in CDB). SANE's coolscan2 also asks for 3 only.
        self.scanner_ready(Status.NO_DOCS)
        out = {}
        for code in COLOR_CODES[:3]:
            r = self.issue(b("25 01 00 00 00") + bytes([code]) + b("00 00 3a 00"), n_in=58)
            out[code] = (r[54] << 24) | (r[55] << 16) | (r[56] << 8) | r[57]
            log.debug("exposure colour %d: %d x 10ns", code, out[code])
        return out

    def _scan(self, g: Geometry, s: ScanSettings, kind: ScanType) -> None:
        self.scanner_ready(Status.NO_DOCS)
        if self.status & Status.NO_DOCS:
            raise NoFilmError("no film or adapter in the scanner", self.sense)
        self.set_boundary(s)
        try:
            self.set_focus(self.focus)
        except CoolscanError as e:  # SANE ignores errors here too
            log.debug("set_focus: %s", e)
        self.scanner_ready(Status.READY)
        if kind == ScanType.NORMAL:
            try:
                self.send_lut(g, s)
            except CoolscanError as e:
                log.debug("send_lut: %s", e)
        self.set_window(g, s, kind)
        try:
            g.exposure.update(self.get_exposure(g))
        except CoolscanError as e:  # informational only; don't abort the scan
            log.warning("could not read back exposure: %s", e)
        if g.n_colors == 3:
            cdb, data = b("1b 00 00 00 03 00"), b("01 02 03")
        else:
            cdb, data = b("1b 00 00 00 04 00"), b("01 02 03 09")
        self.issue(cdb, data)
        if self.status == Status.REISSUE:
            self.issue(cdb, data)

    def autoexposure(self, s: ScanSettings, wb: bool) -> tuple[float, float, float]:
        g = self.geometry(s)
        self._scan(g, s, ScanType.AE_WB if wb else ScanType.AE)
        exp = self.get_exposure(g)
        rgb = (exp[1] / 100.0, exp[2] / 100.0, exp[3] / 100.0)
        log.info("auto-exposure result (R,G,B): %.1f %.1f %.1f", *rgb)
        return rgb

    # ------------------------------------------------------------------ scanning
    def start(self, s: ScanSettings) -> Geometry:
        """Equivalent of sane_start(): focus/AE as requested, then start the scan."""
        self.scanner_ready(Status.NO_DOCS)
        if self.status & Status.NO_DOCS:
            raise NoFilmError("no film or adapter in the scanner", self.sense)
        if s.autofocus:
            g0 = self.geometry(s)
            self.autofocus(g0.focusx, g0.focusy)
        elif s.focus is not None:
            self.focus = s.focus
        else:
            # Keep the lens where it is. Without this the scan would send
            # focus position 0 (SANE's default), which is badly out of focus
            # on the LS-40 (autofocus finds ~160).
            self.read_focus()
        if s.aewb or s.ae:
            s.exposure = 1.0
            s.exposure_rgb = self.autoexposure(s, s.aewb)
        g = self.geometry(s)
        self._scanning = True
        self._lines_read = 0
        self._scan(g, s, ScanType.NORMAL)
        return g

    def read_line(self, g: Geometry, s: ScanSettings) -> bytes:
        """Read one scan line; return raw bytes as delivered (planar per colour)."""
        n = g.line_bytes_in * s.samples_per_scan
        seen = self.scanner_ready(Status.READY)
        if self._lines_read == 0 and seen & Status.NO_DOCS:
            # Seen on the LS-40 with the SA-21 when the frame is past the end of the
            # strip: after SCAN it reports 02-04-01, 06-3F-03, then 02-3A-00-04 once,
            # then "ready", and the first READ fails with 05-2C-00 (sequence error).
            self._scanning = False
            raise NoFilmError(f"no film at frame {s.frame} (past the end of the strip?)", self.sense)
        r = self.issue(b("28 00 00 00 00 00") + be24(n) + b"\x00", n_in=n)
        self._lines_read += 1
        return r

    def finish(self) -> None:
        self._scanning = False

    def cancel(self) -> None:
        try:
            self.issue(b("c0 00 00 00 00 00"), check=False)
        finally:
            self._scanning = False
