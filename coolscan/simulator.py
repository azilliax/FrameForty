"""A simulated LS-40 that speaks the USB framing, for testing without hardware.

It follows the protocol as the SANE coolscan3 backend uses it and is strict:
an out-of-sequence transfer raises, so a framing mistake in the host code
shows up immediately. The image it returns is synthetic.
"""

from __future__ import annotations

import logging

from dataclasses import dataclass

import numpy as np

from .transport import Transport

log = logging.getLogger("coolscan.sim")

# Opcodes with a data-in or data-out phase, and the command lengths the simulator accepts.
DATA_IN = {0x12, 0x25, 0x28, 0xE1}
DATA_OUT = {0x15, 0x24, 0x2A, 0xE0, 0x1B}
CDB_LEN = {0x00: 6, 0x12: 6, 0x15: 6, 0x16: 6, 0x17: 6, 0x1B: 6, 0xC0: 6, 0xC1: 6,
           0x24: 10, 0x25: 10, 0x28: 10, 0x2A: 10, 0xE0: 10, 0xE1: 10}


class SimulatorError(AssertionError):
    """The host broke the protocol (an out-of-sequence or malformed transfer)."""
    pass


@dataclass
class StripModel:
    """A physical film strip in the SA-21, laid out like the real 4-frame test strip.

    Positions are scanner units along the strip from the start of window 1.
    Measured on a real LS-40 + SA-21 (2026-12-10): window 1 starts at the strip's
    leading edge (a little empty gate first) and overlaps window 2 by ~50 rows at
    290 dpi; windows 2, 3, ... follow each other with no overlap; each window only
    captures inside its own slot (up to ~55 units past its nominal end) and
    repeats its last line after that.

    Measured at 2900 dpi on 2026-12-11 (another insertion of the same strip), and
    modelled here:
    * the step between windows 2, 3, ... isn't constant: window 3 started 3 units
      before window 2's nominal end, window 4 started 6 units after window 3's
      (2026-12-10 at 1450 dpi: ~4 units skipped between windows 2 and 3);
    * the strip also moves sideways between windows: -6, -1 and -7 px (units) from
      window 1 to 2, 2 to 3 and 3 to 4;
    * past its nominal end a window darkens progressively (window 3: 4% at +8 units,
      13% at +32, 31% at +48; windows 1 and 2: ~3% at +32);
    * inside their nominal areas neighbouring windows agree within 1%.
    """
    lead_gate: int = 150      # empty gate before the strip's leading edge
    lead_clear: int = 100     # clear film before picture 1
    picture: int = 4060       # picture length
    gap: int = 170            # clear film between pictures
    n_pictures: int = 4
    last_picture: int = 4010  # the real strip's last picture is ~1 mm shorter (35.4 vs 36.2-36.5 mm)
    trail_clear: int = 100    # clear film after the last picture
    overlap12: int = 134      # window 1 overlaps window 2 by this much (real: 1.0-1.2 mm on 2026-12-11)
    # Film between slot k-1's nominal end and slot k's start, for k = 3, 4, ... (negative =
    # overlap), with the slot spacing the firmware uses (4332 on the real LS-40). Real
    # 2026-12-11: -23 and -12 for slots 3 and 4; the last window (5, with the strip's
    # end) roughly +69 (weak match, uncertain).
    window_gaps: tuple = (-23, -12, 69, 0)
    # Sideways position of the film in each window, in units (= px at 2900 dpi), for
    # windows 1, 2, ...: window k sees film column c at its own column c - x_offsets[k-1].
    # Real steps 2026-12-11 at 4332 spacing: -5, -2, -3.
    x_offsets: tuple = (0, -5, -7, -10, -10, -10)
    # fraction of light lost per unit past a window's nominal end. Real, 4332 spacing
    # (2026-12-11): ~2-3% at +32, 3-5% at +63, i.e. ~0.0006/unit. (With SANE's 4351
    # spacing windows sit closer to their slot's limit: 13% at +32, 31% at +48.)
    end_falloff: float = 0.0006
    width_units: int = 2900
    # Black-and-white negative (real 2026-12-12): neutral, and the clear gaps carry dust
    # specks and a brightness falloff across the film, so they aren't "uniform".
    mono: bool = False
    slot_extra: int = 81      # a slot captures this far past its nominal end before smearing
                              # (real 2026-12-11: +81 for window 4 on two insertions at 4332
                              # spacing; with 4351 the window drifts out of its slot and the
                              # limit seen from it shrank to +24)

    @property
    def film_end(self) -> int:
        """Position where the film ends (units)."""
        return self.picture_spans()[-1][1] + self.trail_clear

    def picture_spans(self) -> list[tuple[int, int]]:
        """[start, end) of each picture along the strip (units)."""
        a = self.lead_gate + self.lead_clear
        spans = [(a + k * (self.picture + self.gap), a + k * (self.picture + self.gap) + self.picture)
                 for k in range(self.n_pictures)]
        if self.last_picture:
            spans[-1] = (spans[-1][0], spans[-1][0] + self.last_picture)
        return spans

    def window_start(self, k: int, height: int) -> int:
        """Where window k (1-based) starts along the strip, for windows `height` units tall."""
        if k == 1:
            return 0
        p = height - self.overlap12
        for j in range(3, k + 1):
            p += height + self.window_gaps[min(j - 3, len(self.window_gaps) - 1)]
        return p

    def x_offset(self, k: int) -> int:
        """Sideways position of the film in window k (units)."""
        return self.x_offsets[min(k - 1, len(self.x_offsets) - 1)]

    DETAIL_GRID = 30  # units between the random detail's grid points

    def detail(self, p: float, xu: np.ndarray) -> np.ndarray:
        """Smooth random texture in -1..1 at strip position p and columns xu (units)."""
        g = self.__dict__.get("_grid")
        if g is None:
            rng = np.random.default_rng(1234)
            g = rng.uniform(-1, 1, size=(self.film_end // self.DETAIL_GRID + 3,
                                         self.width_units // self.DETAIL_GRID + 3))
            self.__dict__["_grid"] = g
        fy = p / self.DETAIL_GRID
        fx = np.clip(xu / self.DETAIL_GRID, 0, g.shape[1] - 2.001)
        i, j = int(fy), np.floor(fx).astype(int)
        ty, tx = fy - i, fx - j
        row = g[i] * (1 - ty) + g[i + 1] * ty
        return row[j] * (1 - tx) + row[j + 1] * tx

    def values(self, p: float, x: np.ndarray, color: int) -> np.ndarray:
        """Linear transmission at strip position p, for film column fractions x (0..1)."""
        if p < self.lead_gate or p >= self.film_end:
            return np.full(x.shape, 1.0)  # empty gate: lamp straight through
        if color == 9:
            return np.full(x.shape, 0.9)
        if self.mono:
            for n, (a, b) in enumerate(self.picture_spans()):
                if a <= p < b:
                    t = (0.35 + 0.2 * np.sin(2 * np.pi * (1.3 * x + p / 523.0 + 0.37 * n))
                         + 0.1 * np.sin(2 * np.pi * (3.3 * x - p / 1171.0))
                         + 0.08 * self.detail(p, x * self.width_units))
                    return 0.6 * np.clip(t, 0.03, 1.0)
            clear = 0.6 * (1.0 - 0.12 * (2 * x - 1) ** 2)  # falloff across the film
            # dust specks: deterministic, a few per row
            h = np.sin(np.floor(x * self.width_units) * 12.9898 + np.floor(p / 10) * 78.233) * 43758.5453
            specks = (h - np.floor(h)) > 0.97
            return np.where(specks, clear * 0.45, clear)
        base = {1: 0.8, 2: 0.5, 3: 0.3}[color]  # orange negative base
        for n, (a, b) in enumerate(self.picture_spans()):
            if a <= p < b:
                t = (0.55 + 0.2 * np.sin(2 * np.pi * (1.3 * x + p / 523.0 + 0.37 * n))
                     + 0.15 * np.sin(2 * np.pi * (3.1 * x * (1 + color * 0.1) - p / 1171.0))
                     + 0.08 * np.cos(2 * np.pi * p / 2389.0)
                     # fine random 2D detail, like grain and edges: one true sideways match
                     + 0.08 * self.detail(p, x * self.width_units))
                return base * np.clip(t, 0.05, 1.0)
        return np.full(x.shape, base)


class SimulatedLS40(Transport):
    """A simulated LS-40 behind the Transport interface: commands go in through write(),
    answers come out of read(), exactly as over USB.

    film: film (or a slide) is loaded; n_frames: frame windows the adapter reports (more
    than 1 = strip adapter); busy_polls: TEST UNIT READYs answered "busy" after a
    mechanical command; brightness, channel_gain: how much light the film lets through;
    film_frames, past_end: a strip of that many frames and what a window past its end
    does; strip: a physical strip model instead; burst: largest piece one USB read of
    image data returns; adapter: VPD page 0x01 name (default from the other options).
    """
    # plausible LS-40 numbers (real values come from the device's inquiry page)
    RES_MAX = 2900
    RES_MIN = 290 // 2  # gives a resolution list down to 145 dpi
    BOUNDARY_X = 2900   # ~25.4 mm across the film
    BOUNDARY_Y = 4250   # ~37 mm along the film
    MAXBITS = 12

    DEFAULT_EXPOSURE = {1: 120000, 2: 120000, 3: 100000}

    def __init__(self, film: bool = True, n_frames: int = 1, busy_polls: int = 2, brightness: float = 1.0,
                 channel_gain: tuple[float, float, float] = (1.0, 1.0, 1.0), film_frames: int | None = None,
                 past_end: str = "nofilm", strip: StripModel | None = None, burst: int | None = None,
                 adapter: str | None = None):
        self.brightness = brightness  # >1 makes the default exposure clip, like a real bright slide
        self.channel_gain = channel_gain  # per-channel transmission, e.g. a faded slide with a weak blue
        self.film_frames = film_frames    # strip adapter: frames that have film (None = all)
        # What a real LS-40 + SA-21 did for a frame past the end of a 4-frame strip
        # (2026-12-09): "nofilm" = NO_DOCS after SCAN, then READ fails 05-2C-00;
        # "black" = a normal scan of an all-black image. Both happened.
        if past_end not in ("nofilm", "black"):
            raise ValueError("past_end must be 'nofilm' or 'black'")
        self.past_end = past_end
        self.strip = strip  # physical strip model (SA-21); overrides film_frames
        # Image data comes in DMA bursts of up to 4094 bytes on the real firmware
        # (Nikon-Coolscan-RE); with `burst` set, one USB read returns at most that much.
        self.burst = burst
        self.reads = 0  # image READ commands, for tests
        self._tur_queue: list[tuple[int, int, int, int]] = []
        self._scan_failed = False
        self.film = film
        self._nofilm_info = 0  # info byte of 02-3A-00: 1 after an eject (real SA-21, 2026-12-09)
        self.n_frames = n_frames
        # VPD page 0x01 adapter name: "Mount" (MA-20) or "6Strip" (SA-21) on a real LS-40.
        if adapter is None:
            adapter = "6Strip" if (strip is not None or n_frames > 1) else "Mount"
        self.adapter = adapter
        self.busy_polls = busy_polls
        self._busy = 0
        self.state = "idle"
        self.cdb = b""
        self.pending_in = b""
        self.sense = (0, 0, 0, 0)
        self.windows: dict[int, dict] = {}
        self.exposure = {1: 120000, 2: 120000, 3: 100000, 9: 0}
        self.focus = 500
        self.scan = None
        self.log: list[tuple[str, bytes]] = []
        self.reserved = False
        self.lut_colors = set()

    # ---------------------------------------------------------------- transport
    def write(self, data: bytes) -> None:
        """Host to scanner: a CDB, the 0xD0 phase check or the data-out phase, in that order."""
        data = bytes(data)
        self.log.append(("out", data))
        if self.state == "idle":
            op = data[0]
            if op not in CDB_LEN or len(data) != CDB_LEN[op]:
                raise SimulatorError(f"bad CDB {data.hex(' ')}")
            self.cdb = data
            self.state = "cmd"
        elif self.state == "cmd":
            if data != b"\xd0":
                raise SimulatorError(f"expected phase check 0xd0, got {data.hex(' ')}")
            op = self.cdb[0]
            if op in DATA_OUT:
                self.phase = 2
            elif op == 0x28 and self._scan_failed:
                self.phase = 1  # real LS-40: no data phase, straight to the error status
            elif op in DATA_IN:
                self.phase = 3
            else:
                self.phase = 1
            self.state = "phase"
        elif self.state == "data_out":
            exp = self._out_len(self.cdb)
            if len(data) != exp:
                raise SimulatorError(f"opcode 0x{self.cdb[0]:02x}: data-out {len(data)} bytes, expected {exp}")
            self._execute(self.cdb, data)
            self.state = "status"
        else:
            raise SimulatorError(f"unexpected write in state {self.state}: {data[:16].hex(' ')}")

    def read(self, size: int) -> bytes:
        """Scanner to host: the phase byte, the data-in phase, then the 8 status bytes."""
        if self.state == "phase":
            if size != 1:
                raise SimulatorError("phase read must be 1 byte")
            p = self.phase
            if p == 2:
                self.state = "data_out"
            elif p == 3:
                self.pending_in = self._execute(self.cdb, b"")
                self.state = "data_in"
            else:
                self._execute(self.cdb, b"")
                self.state = "status"
            return bytes([p])
        if self.state == "data_in":
            want = len(self.pending_in)
            if self.cdb[0] == 0x28:
                # Image data may be read in several pieces, never more than is left.
                if not 0 < size <= want:
                    raise SimulatorError(f"READ: host asked {size} bytes, {want} left")
                n = min(size, self.burst or size)
            else:
                if size != want:
                    raise SimulatorError(f"opcode 0x{self.cdb[0]:02x}: host asked {size} bytes, expected {want}")
                n = size
            out, self.pending_in = self.pending_in[:n], self.pending_in[n:]
            if not self.pending_in:
                self.state = "status"
            return out
        if self.state == "status":
            if size != 8:
                raise SimulatorError("status read must be 8 bytes")
            k, asc, ascq, info = self.sense
            self.state = "idle"
            return bytes([0, k, asc, ascq, info, 0, 0, 0])
        raise SimulatorError(f"unexpected read of {size} in state {self.state}")

    # ---------------------------------------------------------------- helpers
    @staticmethod
    def _len24(cdb):
        return (cdb[6] << 16) | (cdb[7] << 8) | cdb[8]

    def _out_len(self, cdb):
        op = cdb[0]
        if op in (0x15, 0x1B):
            return cdb[4]
        return self._len24(cdb)

    def _in_len(self, cdb):
        op = cdb[0]
        if op == 0x12:
            return cdb[4]
        if op == 0xE1:
            return 13
        return self._len24(cdb)

    def _ok(self):
        self.sense = (0, 0, 0, 0)

    # ---------------------------------------------------------------- commands
    def _execute(self, cdb: bytes, data: bytes) -> bytes:
        """Carry out one command; sets self.sense and returns the data-in bytes, if any."""
        op = cdb[0]
        self._ok()
        if op == 0x00:  # TEST UNIT READY
            if self._tur_queue:
                self.sense = self._tur_queue.pop(0)
            elif self._busy > 0:
                self._busy -= 1
                self.sense = (2, 0x04, 0x01, 0)
            elif not self.film:
                self.sense = (2, 0x3A, 0, self._nofilm_info)
            return b""
        if op == 0x12:
            if cdb[1] & 1:
                return self._inquiry_page(cdb[2])[: cdb[4]]
            r = bytearray(36)
            r[8:16] = b"Nikon   "
            r[16:32] = b"LS-40 ED        "
            r[32:36] = b"1.02"
            return bytes(r[: cdb[4]])
        if op == 0x15:
            if len(data) != 20 or int.from_bytes(data[16:18], "big") != self.RES_MAX:
                raise SimulatorError("mode select: bad parameter list")
            return b""
        if op == 0x16:
            self.reserved = True
            return b""
        if op == 0x17:
            self.reserved = False
            return b""
        if op == 0xE0:
            sub = cdb[2]
            if sub == 0xC1:
                self.focus = int.from_bytes(data[1:5], "big")
            elif sub == 0xA0:
                self.focus = 731  # pretend autofocus found something
                self._busy = self.busy_polls
            elif sub in (0xD0, 0xD1, 0x80):
                self._busy = self.busy_polls
                if sub == 0xD0:
                    self.film = False
                    self._nofilm_info = 1
                    # Real LS-40 + SA-21 eject (2026-12-10 trace): 02-04-01 while
                    # moving, 06-28-00 (medium may have changed) once, then 02-3A-00-01.
                    self._tur_queue = [(2, 0x04, 0x01, 0)] * self.busy_polls + [(6, 0x28, 0x00, 0)]
                    self._busy = 0
            return b""
        if op == 0xC1:
            return b""
        if op == 0xE1:
            r = bytearray(13)
            r[1:5] = self.focus.to_bytes(4, "big")
            return bytes(r)
        if op == 0x2A:
            dtc = cdb[2]
            if dtc == 0x88:
                n = int.from_bytes(data[0:2], "big")
                if n != len(data) or data[2] != self.n_frames:
                    raise SimulatorError("set boundary: bad length/frames")
                for k in range(self.n_frames):
                    if data[4 + 16 * k] & 0x80:  # negative start: real LS-40 says 05-26-00
                        self.sense = (5, 0x26, 0x00, 0)
            elif dtc == 0x03:
                if len(data) != 2 * (1 << self.MAXBITS):
                    raise SimulatorError("LUT size mismatch")
                self.lut_colors.add(cdb[4])
            return b""
        if op == 0x24:
            if len(data) != 0x3A or data[7] != 0x32:
                raise SimulatorError("set window: bad descriptor")
            color = data[8]
            win = {
                "resx": int.from_bytes(data[10:12], "big"),
                "resy": int.from_bytes(data[12:14], "big"),
                "x": int.from_bytes(data[14:18], "big"),
                "y": int.from_bytes(data[18:22], "big"),
                "w": int.from_bytes(data[22:26], "big"),
                "h": int.from_bytes(data[26:30], "big"),
                "depth": data[34],
                "samples": (data[48] >> 4) + 1,
                "positive": data[49] & 1,
                "kind": data[50],
                "exposure": int.from_bytes(data[54:58], "big"),
            }
            if win["depth"] not in (8, self.MAXBITS):
                raise SimulatorError(f"unsupported depth {win['depth']}")
            if win["x"] + win["w"] > self.BOUNDARY_X:
                raise SimulatorError("window exceeds boundary")
            self.windows[color] = win
            if color != 9 and win["kind"] == 0x01:
                self.exposure[color] = win["exposure"]
            return b""
        if op == 0x25:
            color = cdb[5]
            if color not in (1, 2, 3):  # real LS-40 behaviour
                self.sense = (5, 0x24, 0, 0)
                return bytes(58)
            r = bytearray(58)
            r[54:58] = self.exposure.get(color, 0).to_bytes(4, "big")
            return bytes(r)
        if op == 0x1B:
            colors = list(data)
            missing = [c for c in colors if c not in self.windows]
            if missing:
                raise SimulatorError(f"scan started without window for colours {missing}")
            w = self.windows[colors[0]]
            if w["kind"] in (0x20, 0x40):  # auto-exposure pass
                self.exposure.update({1: 98000, 2: 105000, 3: 131000})
                return b""
            # Real LS-40 + SA-21 (2026-12-11): a window is placed and limited by the
            # slot (BOUNDARY_Y units) its start falls in, wherever the host asked for it.
            frame = w["y"] // self.BOUNDARY_Y + 1
            empty = self.film_frames is not None and frame > self.film_frames
            if self.strip is not None:
                empty = self.strip.window_start(frame, self.BOUNDARY_Y) >= self.strip.film_end
            if empty and self.past_end == "nofilm":
                # Real LS-40 + SA-21 past the end of the strip (2026-12-09 trace):
                # 02-04-01, 06-3F-03, 02-3A-00-04 once, then ready; READ fails 05-2C-00.
                self._tur_queue = [(2, 0x04, 0x01, 0), (6, 0x3F, 0x03, 0), (2, 0x3A, 0x00, 0x04)]
                self._scan_failed = True
                self.scan = None
                return b""
            self._scan_failed = False
            pitch = self.RES_MAX // w["resx"]
            self.scan = {
                "colors": colors,
                "width": w["w"] // pitch,
                "height": w["h"] // pitch,
                "depth": w["depth"],
                "samples": w["samples"],
                "line": 0,
                "y0": w["y"],
                "frame": frame,
                "pitch_y": self.RES_MAX // w["resy"],
                "empty": empty,
            }
            return b""
        if op == 0x28:
            if self._scan_failed:
                self.sense = (5, 0x2C, 0x00, 0)
                return b""
            if self.scan is None:
                raise SimulatorError("READ without an active scan")
            self.reads += 1
            return self._make_lines(self._len24(cdb))
        if op == 0xC0:
            self.scan = None
            return b""
        raise SimulatorError(f"unhandled opcode 0x{op:02x}")

    # Supported-page lists (VPD page 0x00) read from a real LS-40, firmware 1.05 (2026-12-11).
    VPD_PAGES = {
        "Mount": [0x00, 0x01, 0x40, 0x41, 0x50, 0x51, 0x60, 0x61, 0xC1, 0xD1, 0xE1, 0xF0, 0xF8, 0xFB, 0xFC],
        "6Strip": [0x00, 0x01, 0x40, 0x41, 0x46, 0x50, 0x51, 0x60, 0x61, 0xC1, 0xD1, 0xE1, 0xF0, 0xF8, 0xE2,
                   0xFB, 0xFC],
    }

    def _inquiry_page(self, page: int) -> bytes:
        """VPD page `page`: 0x00 (pages supported), 0x01 (adapter) or 0xC1 (capabilities)."""
        if page == 0x00:
            pages = self.VPD_PAGES.get(self.adapter, self.VPD_PAGES["Mount"])
            return bytes([0x06, 0x00, 0x00, len(pages)] + pages)
        if page == 0x01:
            # Real layout: 06 01 00 <n> <len> <name> 00, <len> counting the NUL
            name = self.adapter.encode("ascii") + b"\0"
            return bytes([0x06, 0x01, 0x00, len(name) + 1, len(name)]) + name
        if page != 0xC1:
            return bytes(4)
        r = bytearray(90)
        r[3] = len(r) - 4
        w16 = lambda o, v: r.__setitem__(slice(o, o + 2), v.to_bytes(2, "big"))
        w32 = lambda o, v: r.__setitem__(slice(o, o + 4), v.to_bytes(4, "big"))
        w16(18, self.RES_MAX); w16(20, self.RES_MAX); w16(22, self.RES_MIN)
        w32(36, self.BOUNDARY_X)
        w16(40, self.RES_MAX); w16(42, self.RES_MAX); w16(44, self.RES_MIN)
        w32(58, self.BOUNDARY_Y)
        r[75] = self.n_frames
        w16(76, 0); w16(78, 1000)
        r[82] = self.MAXBITS
        return bytes(r)

    def _make_lines(self, nbytes: int) -> bytes:
        """One READ: any whole number of lines, but not past the end of the image."""
        s = self.scan
        first = self._make_line()
        if nbytes % len(first):
            raise SimulatorError(f"READ asked for {nbytes} bytes, not a whole number of {len(first)}-byte lines")
        count = nbytes // len(first)
        if s["line"] - 1 + count > s["height"]:
            raise SimulatorError(f"READ of {count} lines from line {s['line'] - 1} runs past the "
                                 f"image height {s['height']}")
        return first + b"".join(self._make_line() for _ in range(count - 1))

    def _make_line(self) -> bytes:
        """The next line of the scan in the scanner's format: colour-planar, per sample."""
        s = self.scan
        W, depth, samples = s["width"], s["depth"], s["samples"]
        y = s["line"]
        s["line"] += 1
        maxv = (1 << depth) - 1
        x = np.arange(W, dtype=np.float64)
        fy = y / max(1, s["height"] - 1)
        planes = []
        if self.strip is not None and not s.get("empty"):
            # Position inside this window's slot; past the slot end the real scanner
            # repeats the last line.
            local = s["y0"] - (s["frame"] - 1) * self.BOUNDARY_Y + y * s["pitch_y"]
            local = min(local, self.BOUNDARY_Y + self.strip.slot_extra - 1)
            p = self.strip.window_start(s["frame"], self.BOUNDARY_Y) + local
            fx = (x + 0.5) / W + self.strip.x_offset(s["frame"]) / self.strip.width_units
            falloff = 1.0 - self.strip.end_falloff * max(0, local - self.BOUNDARY_Y + 1)
        for c in s["colors"]:
            if s.get("empty"):  # past the end of the strip, "black" variant
                v = np.zeros(W)
            elif self.strip is not None:
                v = self.strip.values(p, fx, c) * falloff
                if c != 9:
                    k = {1: 0, 2: 1, 3: 2}[c]
                    v = v * self.channel_gain[k] * self.windows[c]["exposure"] / self.DEFAULT_EXPOSURE[c]
            elif c == 9:  # infrared: bright with a few dark "dust" spots
                v = np.full(W, 0.9)
                for cx, cy, rad in ((0.3, 0.3, 0.01), (0.7, 0.6, 0.02)):
                    d = np.hypot(x / W - cx, fy - cy)
                    v[d < rad] = 0.1
            else:
                k = {1: 0, 2: 1, 3: 2}[c]
                v = 0.5 + 0.45 * np.sin(2 * np.pi * (x / W * (k + 1) + fy))
                v = v * self.brightness * self.channel_gain[k] * self.windows[c]["exposure"] / self.DEFAULT_EXPOSURE[c]
            planes.append(np.clip(np.round(v * maxv), 0, maxv).astype(np.int64))
        out = bytearray()
        odd = 1 if (depth == 8 and W & 1) else 0
        for _ in range(samples):
            for p in planes:
                if depth == 8:
                    out += bytes(odd) + p.astype(np.uint8).tobytes()
                else:
                    out += p.astype(">u2").tobytes()
        return bytes(out)
