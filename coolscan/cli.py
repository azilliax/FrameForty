"""Command-line test tool for Nikon Coolscan USB film scanners.

Commands: devices, probe, load, eject, reset, preview, scan, strip, process and gui.
Exit codes: 0 done, 1 no scanner found (devices), 2 error, 3 no film, 130 interrupted.
"""

from __future__ import annotations

import argparse
import contextlib
import logging
import os
import platform
import sys
import time

import numpy as np

from . import __version__
from .imaging import auto_levels_8bit, decode_line, gamma_8bit, split_rgb_ir, write_png, write_tiff
from .metering import clipped_fraction, looks_empty, meter_exposure
from .protocol import Coolscan, CoolscanError, NoFilmError, ScanSettings
from .transport import TransportError

log = logging.getLogger("coolscan")


def setup_logging(args) -> None:
    """Log to stderr (debug with -v) and, with --trace FILE, everything to FILE."""
    root = logging.getLogger()
    root.setLevel(logging.DEBUG)
    con = logging.StreamHandler(sys.stderr)
    con.setLevel(logging.DEBUG if args.verbose else logging.INFO)
    con.setFormatter(logging.Formatter("%(message)s"))
    root.addHandler(con)
    if getattr(args, "trace", None):
        fh = logging.FileHandler(args.trace, mode="w", encoding="utf-8")
        fh.setLevel(logging.DEBUG)
        fh.setFormatter(logging.Formatter("%(asctime)s.%(msecs)03d %(name)-14s %(message)s", "%H:%M:%S"))
        root.addHandler(fh)
        log.debug("coolscan-test %s, Python %s, %s %s", __version__, platform.python_version(), platform.system(), platform.release())


@contextlib.contextmanager
def open_scanner(args):
    """Context manager: an opened Coolscan, the real one on USB or the simulated LS-40."""
    if args.simulate:
        from .simulator import SimulatedLS40

        if args.sim_strip:
            from .simulator import StripModel

            transport = SimulatedLS40(n_frames=6, strip=StripModel(**_strip_opts(getattr(args, "sim_strip_opts", None))))
        else:
            transport = SimulatedLS40(film=not args.sim_no_film, n_frames=args.sim_frames, brightness=args.sim_brightness)
        poll = 0.01
    else:
        from .transport import UsbTransport

        transport = UsbTransport(trace=bool(args.trace) or args.verbose)
        poll = 1.0
    cs = Coolscan(transport, poll_s=poll)
    if getattr(args, "read_kb", None) is not None:
        cs.read_chunk_bytes = args.read_kb * 1024
    try:
        cs.open()
        if getattr(args, "frame_offset", None):
            # Experimental (2026-12-11): the SA-21's slots look like 4332 units, not
            # SANE's 4351; this lets the hardware test measure the windows with it.
            # (Since then the strip adapter's default is the slot spacing itself, see
            # Coolscan.read_adapter; this overrides whichever default applies.)
            log.info("frame offset %d (instead of %d)", args.frame_offset, cs.info.frame_offset)
            cs.info.frame_offset = args.frame_offset
        yield cs
    finally:
        cs.close()


# ---------------------------------------------------------------------- commands
def _strip_opts(text):
    """StripModel keyword arguments from "key=value,..." (lists as a:b:c)."""
    out = {}
    for kv in (text or "").split(","):
        if not kv:
            continue
        k, v = kv.split("=", 1)
        if k in ("window_gaps", "x_offsets"):
            out[k] = tuple(int(x) for x in v.split(":"))
        elif k == "mono":
            out[k] = v in ("1", "true", "True")
        elif k == "end_falloff":
            out[k] = float(v)
        else:
            out[k] = int(v)
    return out


def cmd_devices(args) -> int:
    """`coolscan devices`: list the Coolscans on USB (no scanner is opened)."""
    from .transport import find_devices

    try:
        devs = find_devices()
    except TransportError as e:
        print(e)
        return 2
    except Exception as e:  # pyusb raises NoBackendError etc.
        print(f"USB access failed: {e}")
        return 2
    if not devs:
        print("No Nikon Coolscan found on USB.")
        if platform.system() == "Windows":
            print("On Windows: is the scanner switched on, and is it bound to WinUSB (see README, Zadig)?")
        return 1
    for dev, name in devs:
        print(f"{name}: USB {dev.idVendor:04x}:{dev.idProduct:04x}, bus {dev.bus}, address {dev.address}")
    return 0


def cmd_probe(args) -> int:
    """`coolscan probe`: identify the scanner and print what it reports."""
    with open_scanner(args) as cs:
        i = cs.info
        print(f"Scanner       : {i.vendor} {i.product} (firmware {i.revision}), model {i.model}")
        print(f"Bit depth     : up to {i.maxbits} bits per channel")
        print(f"Resolution X  : optical {i.resx_optical}, {i.resx_min}-{i.resx_max} dpi")
        print(f"Resolution Y  : optical {i.resy_optical}, {i.resy_min}-{i.resy_max} dpi")
        print(f"Scan area     : {i.boundaryx} x {i.boundaryy} px at {i.resx_max} dpi "
              f"({i.boundaryx * i.unit_mm:.1f} x {i.boundaryy * i.unit_mm:.1f} mm)")
        print(f"Adapter       : {i.adapter_desc}" + (f" (firmware name {i.adapter!r})" if i.adapter else ""))
        print(f"Frames        : {i.n_frames} (adapter-dependent), frame offset {i.frame_offset}")
        print(f"Focus range   : {i.focus_min}-{i.focus_max}")
        film = cs.film_present()
        print(f"Film loaded   : {'yes' if film else 'no'}")
        if film:
            try:
                print(f"Focus position: {cs.read_focus()}")
            except CoolscanError as e:
                print(f"Focus position: unavailable ({e})")
        if args.verbose:
            print("Inquiry page C1:", i.raw_c1.hex(" "))
    return 0


def cmd_simple(action):
    """A command that just calls Coolscan.<action>() (eject, load, reset)."""
    def run(args) -> int:
        with open_scanner(args) as cs:
            getattr(cs, action)()  # waits for the mechanics itself
            print(f"{action}: done")
        return 0
    return run


def build_settings(args, preview: bool) -> ScanSettings:
    """ScanSettings from the command-line options."""
    s = ScanSettings(
        preview=preview,
        # Negatives are scanned uninverted and converted in software (coolscan/negative.py):
        # the raw scan stays the archival negative, and the scanner's own inversion wasn't
        # consistent between strip windows (2026-12-10). A preview still uses it.
        negative=bool(args.negative) and preview,  # (None = detect from the scan)
        infrared=getattr(args, "infrared", False),
        samples_per_scan=getattr(args, "samples", 1),
        frame=args.frame or 1,
        subframe_mm=args.frame_shift,
        autofocus=bool(args.autofocus),
        focus=args.focus,
        ae=getattr(args, "ae", False),
        aewb=getattr(args, "aewb", False),
    )
    if preview:
        s.preview_resolution = args.dpi
    else:
        s.resolution = args.dpi
    if args.exposure:
        s.exposure_rgb = tuple(args.exposure)
    return s


def adjust_exposure(rgb, ev: float):
    """Exposure scaled by `ev` stops (x 2**ev on every channel, so the balance is kept)."""
    if not -3 <= ev <= 3:
        raise ValueError(f"exposure adjustment must be between -3 and +3 stops, not {ev:g}")
    if ev == 0:
        return tuple(rgb)
    f = 2.0 ** ev
    out = tuple(v * f for v in rgb)
    log.info("exposure adjusted by %+.2g EV (x%.3f): R,G,B = %.0f, %.0f, %.0f", ev, f, *out)
    return out


def run_scan(cs: Coolscan, s: ScanSettings, args):
    """Meter (unless an exposure was given), apply --exposure-ev, scan and check the result.

    Returns (img, geometry).
    """
    i = cs.info
    if not s.preview:
        s.depth = 8 if args.depth == "8" else i.maxbits
    if args.meter and not (args.exposure or s.ae or s.aewb):
        balance = getattr(args, "meter_balance", None)
        if balance is None:
            balance = bool(getattr(args, "color", False))
        s.exposure_rgb = meter_exposure(cs, s, balance=balance)
        s.exposure = 1.0
    ev = getattr(args, "exposure_ev", 0.0) or 0.0
    if ev and (s.ae or s.aewb):
        log.warning("the exposure adjustment isn't used with the scanner's auto-exposure (--ae / --aewb)")
    else:
        s.exposure_rgb = adjust_exposure(s.exposure_rgb, ev)
    img, g = read_scan(cs, s)
    full = 65535 if g.bytes_per_pixel == 2 else 255
    if i.n_frames > 1 and looks_empty(img, full):
        log.warning("Frame %d is all black: probably no film there (past the end of the strip?). "
                    "The scanner reported %d frame(s).", s.frame, i.n_frames)
    log_clipping(img, full)
    return img, g


def log_clipping(img, full) -> None:
    """Report clipped highlights per channel; a warning above 0.5% of the picture."""
    clip = clipped_fraction(img, full)
    msg = "Clipped highlights: R %.2f%%, G %.2f%%, B %.2f%%" % tuple(100 * c for c in clip)
    (log.warning if max(clip) > 0.005 else log.info)(msg + (" - consider a lower --exposure" if max(clip) > 0.005 else ""))


def read_scan(cs: Coolscan, s: ScanSettings):
    """Start a scan with settings `s` and read the whole image; returns (img, geometry)."""
    g = cs.start(s)
    log.info("Scanning %d x %d px at %d dpi, %d-bit, %d channel(s)%s",
             g.width, g.height, g.real_resx, g.real_depth, g.n_colors,
             ", negative" if s.negative else "")
    log.info("Exposure (10 ns units): %s", ", ".join(f"{'RGBI'[k]}={g.exposure.get(c, 0)}" for k, c in enumerate((1, 2, 3, 9)[: g.n_colors])))
    dtype = np.uint16 if g.bytes_per_pixel == 2 else np.uint8
    img = np.zeros((g.height, g.width, g.n_colors), dtype=dtype)
    t0 = time.monotonic()
    last = 0.0
    try:
        for y, raw in enumerate(cs.iter_lines(g, s)):
            img[y] = decode_line(raw, g, s.samples_per_scan)
            now = time.monotonic()
            if now - last > 1.0 or y == g.height - 1:
                last = now
                pct = 100 * (y + 1) / g.height
                sys.stderr.write(f"\r  line {y + 1}/{g.height} ({pct:.0f}%)  {now - t0:.0f}s ")
                sys.stderr.flush()
        sys.stderr.write("\n")
    except KeyboardInterrupt:
        sys.stderr.write("\nCancelled, stopping scanner...\n")
        cs.cancel()
        raise
    cs.finish()
    log.info("Scan finished in %.1f s (%d line(s) per READ)", time.monotonic() - t0, cs.lines_per_read(g, s))
    return img, g


def _out_paths(out: str):
    """(path without extension, lower-case extension)."""
    base, ext = os.path.splitext(out)
    return base, ext.lower()


def cmd_preview(args) -> int:
    """`coolscan preview`: a low-resolution 8-bit PNG."""
    with open_scanner(args) as cs:
        s = build_settings(args, preview=True)
        img, g = run_scan(cs, s, args)
    rgb, _ = split_rgb_ir(img)
    if args.rotate:
        rgb = np.rot90(rgb, k=-args.rotate // 90)
    write_png(args.out, auto_levels_8bit(rgb) if args.stretch else gamma_8bit(rgb, 255))
    print(f"Saved preview: {args.out} ({rgb.shape[1]} x {rgb.shape[0]})")
    return 0


# Defaults for the strip-only options, used when `scan` hands over to `strip`.
STRIP_DEFAULTS = {"pictures": None, "survey_only": False, "survey_dpi": None, "margin": 0.5}


def cmd_scan(args) -> int:
    """`coolscan scan`: one window to TIFF; with the SA-21 and no --frame, hands over to `strip`."""
    with open_scanner(args) as cs:
        # With the SA-21 a single window cuts pictures in two (they straddle windows on
        # the real scanner), so `scan` scans whole pictures unless a window was named.
        if cs.info.is_strip_adapter and args.frame is None and not args.frame_shift:
            if args.ae or args.aewb:
                raise CoolscanError("--ae / --aewb aren't available for strips; drop them or name a "
                                    "window with --frame N")
            redirect = True
        else:
            redirect = False
            s = build_settings(args, preview=False)
            img, g = run_scan(cs, s, args)
            info = cs.info
    if redirect:
        print("SA-21 strip adapter detected: scanning every picture on the strip "
              "(as `coolscan strip`; use --frame N for one raw window).")
        for k, v in STRIP_DEFAULTS.items():
            setattr(args, k, v)
        return cmd_strip(args)
    save_scan(img, g, info, s, args, args.out)
    return 0


def save_scan(img, g, info, s, args, out) -> None:
    """Write the raw scan (+ infrared, proof) and, with --dust/--color, NAME_final."""
    rgb, ir = split_rgb_ir(img)
    if args.rotate:
        k = -args.rotate // 90
        rgb = np.rot90(rgb, k=k)
        ir = np.rot90(ir, k=k) if ir is not None else None
    base, ext = _out_paths(out)
    negative = resolve_film(getattr(args, "negative", None), rgb)
    film_desc = {"colour": NEGATIVE_DESC, "bw": BW_DESC}.get(negative, "positive")
    desc = f"{info.vendor} {info.product} fw {info.revision}; {g.real_resx} dpi; {g.real_depth}-bit; " \
           f"{film_desc}; exposure {g.exposure}"
    write_tiff(out, np.ascontiguousarray(rgb), dpi=g.real_resx, description=desc)
    print(f"Saved scan: {out} ({rgb.shape[1]} x {rgb.shape[0]}, {rgb.dtype})")
    if ir is not None:
        ir_path = f"{base}_ir{ext or '.tif'}"
        write_tiff(ir_path, np.ascontiguousarray(ir), dpi=g.real_resx, description=desc + "; infrared")
        print(f"Saved infrared: {ir_path}")
    if args.jpeg_proof:
        proof = f"{base}_proof.png"
        write_png(proof, gamma_8bit(rgb, 65535 if rgb.dtype == np.uint16 else 255))
        print(f"Saved quick-look proof: {proof}")
    if args.dust or args.color or negative:
        process_and_save(rgb, ir, f"{base}_final{ext or '.tif'}", dpi=g.real_resx, description=desc,
                         dust=args.dust, color=args.color or negative, negative=negative,
                         sensitivity=args.sensitivity,
                         strength=args.strength, saturation=args.saturation,
                         save_mask=args.save_mask, proof=args.jpeg_proof)


def cmd_strip(args) -> int:
    """`coolscan strip`: survey the strip, then scan each picture whole and join its parts."""
    from dataclasses import replace

    from .strip import LAST_WINDOW_LIMIT, join, metering_rows, plan, survey

    base, ext = _out_paths(args.out)
    ext = ext or ".tif"
    wanted = None
    if args.pictures:
        wanted = {int(v) for v in args.pictures.split(",") if v.strip()}
    with open_scanner(args) as cs:
        i = cs.info
        if i.adapter and not i.is_strip_adapter:
            raise CoolscanError(f"strip mode needs the SA-21 strip film adapter, but the scanner reports: "
                                f"{i.adapter_desc}. Use `coolscan scan` instead.")
        s = build_settings(args, preview=False)
        s.depth = 8 if args.depth == "8" else i.maxbits
        # (s.negative is never set here: real LS-40 + SA-21 2026-12-10, the scanner inverted
        # window 1 but not windows 2-5. Negatives are converted in software instead.)
        t0 = time.monotonic()
        lay = survey(cs, s, read_scan, dpi=args.survey_dpi)
        u = i.unit_mm
        o12 = f"{lay.overlap12 * u:.1f} mm" if lay.overlap12_known else "an unknown amount (assumed 0)"
        print(f"Survey: {len(lay.windows)} window(s) with film, {len(lay.pictures)} picture(s) "
              f"({time.monotonic() - t0:.0f} s); window 1 overlaps window 2 by {o12}")
        for pic in lay.pictures:
            spans = ", ".join(f"window {p.window}" for p in plan(lay, pic, 0, 0))
            print(f"  picture {pic.number}: {pic.start * u:6.1f}-{pic.end * u:6.1f} mm along the strip, "
                  f"{pic.length_mm(u):.1f} mm long, in {spans}")
        survey_png = f"{base}_survey.png"
        write_png(survey_png, _survey_montage(lay))
        print(f"Saved survey: {survey_png}")
        if args.survey_only:
            return 0
        margin = int(round(args.margin / u))
        reg = int(round(1.0 / u))  # 1 mm of overlap to register window 1 / window 2
        for pic in lay.pictures:
            if wanted is not None and pic.number not in wanted:
                continue
            parts = plan(lay, pic, margin, reg, pitch=cs.geometry(s).pitchy)
            if parts[-1].open_end:
                log.warning("picture %d runs to the end of window %d, the last window with film; it may "
                            "go on past what the scanner can reach (kept up to %.1f mm past that window's end)",
                            pic.number, parts[-1].window, LAST_WINDOW_LIMIT * u)
            elif parts[-1].cut_end:
                log.warning("picture %d: its end lies past what can be scanned and joined reliably "
                            "(window %d has no film, or can't be registered); the picture stops %.1f mm "
                            "past window %d's end (up to %.1f mm of the planned range, frame edge and "
                            "margin, left out)", pic.number, parts[-1].window + 1, LAST_WINDOW_LIMIT * u,
                            parts[-1].window, parts[-1].cut_end * u)
            main = max(parts, key=lambda p: p.ymax - p.ymin)
            m0, m1 = metering_rows(lay, pic, main)  # the picture only: margins may hold empty gate
            ps = replace(s, frame=main.window, ymin=m0, ymax=m1, ae=False, aewb=False)
            if args.autofocus:
                g0 = cs.geometry(ps)
                cs.autofocus(g0.focusx, g0.focusy)
            elif args.focus is None:
                cs.read_focus()
            focus = args.focus if args.focus is not None else cs.focus
            if args.exposure:
                exp = tuple(args.exposure)
            elif args.meter:
                balance = args.meter_balance if args.meter_balance is not None else bool(args.color)
                exp = meter_exposure(cs, ps, balance=balance)
            else:
                exp = tuple(s.exposure_rgb)
            exp = adjust_exposure(exp, args.exposure_ev)  # the survey keeps its own metering
            print(f"Picture {pic.number}: {len(parts)} part(s), focus {focus}, "
                  f"exposure R,G,B = {exp[0]:.0f}, {exp[1]:.0f}, {exp[2]:.0f}")
            pieces = []
            for part in parts:
                q = replace(s, frame=part.window, ymin=part.ymin, ymax=part.ymax, autofocus=False,
                            focus=focus, ae=False, aewb=False, exposure=1.0, exposure_rgb=exp)
                img, g = read_scan(cs, q)
                pieces.append((part, img))
            img = join(pieces, g.pitchy, lay.window_height, g.pitchx)
            log_clipping(img, 65535 if g.bytes_per_pixel == 2 else 255)
            save_scan(img, g, i, s, args, f"{base}_{pic.number}{ext}")
    return 0


def _survey_montage(lay) -> np.ndarray:
    """The survey windows side by side, for a quick look at what was found."""
    h = max(w.image.shape[0] for w in lay.windows)
    tiles = []
    for w in lay.windows:
        t = np.full((h, w.image.shape[1] + 8, 3), 255, np.uint8)
        t[: w.image.shape[0], : w.image.shape[1]] = w.image
        tiles.append(t)
    return np.concatenate(tiles, axis=1)


NEGATIVE_DESC = "colour negative film, uninverted"
BW_DESC = "black-and-white negative film, uninverted"


def resolve_film(choice, rgb, desc: str = ""):
    """What to convert: "colour" or "bw" (negatives) or False, from --negative/--positive
    (True/False/None = detect), the scan's description, or the scan itself."""
    if choice is False:
        return False
    if BW_DESC in desc:
        return "bw"
    if NEGATIVE_DESC in desc:
        return "colour"
    from .negative import film_type

    kind, why = film_type(rgb)
    if choice is True:
        return "bw" if kind == "bw" else "colour"
    if kind == "colour":
        print(f"Colour negative film detected ({why}): converting to a positive (--positive turns this off)")
        return "colour"
    if kind == "bw":
        print(f"Black-and-white negative film detected ({why}): converting to a greyscale positive "
              f"(--positive turns this off)")
        return "bw"
    log.info("positive film (%s)", why)
    return False


def process_and_save(rgb, ir, out_path, *, dpi=None, description="", dust=True, color=True, negative=False,
                     sensitivity=1.0, strength=1.0, saturation=1.0, save_mask=False, proof=False) -> None:
    """Dust removal and/or colour correction on a linear scan, written as <out_path>.

    With colour correction the output is 16-bit sRGB with an embedded sRGB profile;
    with dust removal only it stays linear like the raw scan.
    """
    base, _ = _out_paths(out_path)
    img = rgb
    notes = []
    mask = None
    if dust and negative == "bw":
        # Silver blocks infrared just like it blocks light: the IR channel shows the picture,
        # so marks are found in the picture itself (coolscan/marks.py).
        from .marks import MarkParams, remove_marks

        img, mres = remove_marks(img, MarkParams.for_sensitivity(sensitivity))
        mask = mres.mask
        notes.append(f"dust and scratches removed without infrared: {mres.describe()}")
        print(f"Dust and scratch removal (from the picture: infrared can't be used on black-and-white "
              f"film): {mres.describe()} in {mres.seconds:.1f} s")
    elif dust:
        from .dust import DustParams, remove_dust

        t0 = time.time()
        img, res = remove_dust(img, ir, DustParams.for_sensitivity(sensitivity))
        mask = res.mask
        notes.append("infrared dust removal")
        print(f"Dust removal: {res.fraction * 100:.2f}% of the film area corrected in {time.time() - t0:.1f} s")
    icc = None
    if negative:
        from .negative import invert

        t0 = time.time()
        img, nres = invert(img, mono=negative == "bw")
        color = True
        notes.append(f"negative converted: {nres.describe()}")
        print(f"Negative conversion: {nres.describe()} ({time.time() - t0:.1f} s)")
    if color:
        from .color import ColorParams, correct_color, srgb_icc_profile

        t0 = time.time()
        img, cres = correct_color(img, None if negative == "bw" else ir,
                                  ColorParams(strength=0.0 if negative == "bw" else strength, saturation=saturation))
        icc = srgb_icc_profile()
        if negative == "bw":
            img, icc = img[..., 1], None  # greyscale: the three channels are the same
        notes.append(f"colour correction: {cres.describe()}; sRGB")
        print(f"Colour correction: {cres.describe()} ({time.time() - t0:.1f} s)")
    desc = "; ".join(([description] if description else []) + notes)
    write_tiff(out_path, np.ascontiguousarray(img), dpi=dpi, description=desc, icc=icc)
    print(f"Saved processed scan: {out_path}" + (" (greyscale)" if negative == "bw" else " (sRGB)" if color
                                                  else " (linear)"))
    if save_mask and mask is not None:
        mask_path = f"{base}_mask.png"
        write_png(mask_path, (mask * 255).astype(np.uint8))
        print(f"Saved dust mask: {mask_path}")
    if proof:
        proof_path = f"{base}_proof.png"
        full = 65535 if img.dtype == np.uint16 else 255
        p8 = (img.astype(np.uint32) * 255 // full).astype(np.uint8) if color else gamma_8bit(img, full)
        write_png(proof_path, p8)
        print(f"Saved quick-look proof: {proof_path}")


# Notes processing adds to a description: a file carrying one is a finished picture.
PROCESSED_MARKS = ("infrared dust removal", "dust and scratches removed without infrared", "negative converted:",
                   "colour correction:")


def cmd_process(args) -> int:
    """`coolscan process`: dust removal, negative conversion and colour correction on a raw scan."""
    import tifffile

    if not (args.dust or args.color):
        print("Error: nothing to do (both --no-dust and --no-color given).", file=sys.stderr)
        return 2
    base, ext = _out_paths(args.input)
    rgb = tifffile.imread(args.input)
    if rgb.ndim != 3 or rgb.shape[2] < 3:
        print(f"Error: {args.input} is not an RGB image.", file=sys.stderr)
        return 2
    rgb = rgb[..., :3]
    ir_path = args.ir or f"{base}_ir{ext or '.tif'}"
    ir = None
    if os.path.exists(ir_path):
        ir = tifffile.imread(ir_path)
        if ir.ndim == 3:
            ir = ir[..., 0]
        if rgb.shape[:2] != ir.shape:
            print(f"Error: image {rgb.shape[1]}x{rgb.shape[0]} and infrared {ir.shape[1]}x{ir.shape[0]} differ in size.",
                  file=sys.stderr)
            return 2
    ir_missing = ir is None and args.dust
    out = args.out or f"{base}_final{ext or '.tif'}"
    dpi = None
    with tifffile.TiffFile(args.input) as tf:
        page = tf.pages[0]
        desc = page.description or ""
        if desc.startswith("{"):   # tifffile's own JSON shape metadata, not a scan description
            desc = ""
        xres = page.tags.get("XResolution")
        if xres is not None:
            num, den = xres.value
            dpi = int(round(num / den)) if den else None
    done = [m for m in PROCESSED_MARKS if m in desc]
    if done:
        # (FrameForty can save only the finished picture, as NAME.tif: processing it again
        # would convert a negative twice.)
        print(f"Error: {args.input} is already a finished picture ({done[0]}); process works on a raw scan. "
              "Keep the raw scan when scanning (the app's \"Also Keep Raw Scans\") to process it again later.",
              file=sys.stderr)
        return 2
    negative = args.negative
    if negative is None and not args.color:
        negative = False  # --no-color: leave a negative as it is
    if negative is None and "; negative;" in desc:
        negative = False  # inverted by the scanner (older versions): refused below with --color
    # ("positive" in descriptions from before 2026-12-12 only meant "not --negative")
    negative = resolve_film(negative, rgb, desc)
    if ir_missing and negative != "bw":  # (black-and-white film doesn't use infrared)
        print(f"Error: infrared file {ir_path} not found (scan with --infrared, pass --ir, or use --no-dust).",
              file=sys.stderr)
        return 2
    if (args.color or negative) and "; negative;" in desc:
        print("Error: this scan was inverted by the scanner (older versions of this app); it can't be "
              "converted again (use --no-color).", file=sys.stderr)
        return 2
    if negative and not args.color:
        print("Error: a negative is always converted with colour correction (drop --no-color).", file=sys.stderr)
        return 2
    process_and_save(rgb, ir, out, dpi=dpi, description=desc, dust=args.dust, color=args.color, negative=negative,
                     sensitivity=args.sensitivity, strength=args.strength, saturation=args.saturation,
                     save_mask=args.save_mask, proof=args.jpeg_proof)
    return 0


def cmd_gui(args) -> int:
    """`coolscan gui`: the local web interface (coolscan/gui.py)."""
    from .gui import serve

    sim = []
    if args.simulate:
        if args.sim_strip:
            sim.append("--sim-strip")
        if args.sim_frames != 1:
            sim += ["--sim-frames", str(args.sim_frames)]
    if not os.path.isdir(args.folder):
        print(f"Error: folder {args.folder} doesn't exist.", file=sys.stderr)
        return 2
    return serve(args.folder, args.port, not args.no_browser, args.simulate, sim)


# ---------------------------------------------------------------------- parser
def make_parser() -> argparse.ArgumentParser:
    """The argument parser for every command."""
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--trace", metavar="FILE", help="write a full USB/protocol trace to FILE")
    common.add_argument("-v", "--verbose", action="store_true", help="show debug output")
    common.add_argument("--read-kb", type=int, metavar="KB",
                        help="image data asked for per READ, in KiB (default 256; 0 = one line per READ, the old way)")
    common.add_argument("--simulate", action="store_true", help="use the built-in simulated LS-40 (no hardware)")
    common.add_argument("--frame-offset", type=int, metavar="UNITS",
                        help="experimental: spacing of strip frame windows in scanner units "
                             "(default from SANE: 4351 on the LS-40; the SA-21's slots look like 4332)")
    common.add_argument("--sim-no-film", action="store_true", help=argparse.SUPPRESS)
    common.add_argument("--sim-frames", type=int, default=1, help=argparse.SUPPRESS)
    common.add_argument("--sim-brightness", type=float, default=1.6, help=argparse.SUPPRESS)
    common.add_argument("--sim-strip", action="store_true", help=argparse.SUPPRESS)
    # simulated strip variants, "key=value,..." (lists as a:b:c), e.g. mono=1,lead_clear=10:
    # lets tests run the Python and native engines on the same strips
    common.add_argument("--sim-strip-opts", help=argparse.SUPPRESS)

    p = argparse.ArgumentParser(prog="coolscan", description="Test tool for Nikon Coolscan IV ED (LS-40) and related USB film scanners.")
    p.add_argument("--version", action="version", version=f"coolscan-test {__version__}")
    sub = p.add_subparsers(dest="command", required=True)

    sub.add_parser("devices", parents=[common], help="list Coolscans visible on USB").set_defaults(func=cmd_devices)
    sub.add_parser("probe", parents=[common], help="identify the scanner and report its capabilities").set_defaults(func=cmd_probe)
    sub.add_parser("eject", parents=[common], help="eject film / slide").set_defaults(func=cmd_simple("eject"))
    sub.add_parser("load", parents=[common], help="load film (strip adapter / feeder)").set_defaults(func=cmd_simple("load"))
    sub.add_parser("reset", parents=[common], help="reset the scanner mechanics").set_defaults(func=cmd_simple("reset"))

    def scan_opts(sp, default_dpi, af_default, frames=True):
        """Options shared by preview, scan and strip."""
        sp.add_argument("-o", "--out", required=True, help="output file")
        sp.add_argument("--dpi", type=int, default=default_dpi, help="resolution (rounded to an integer fraction of the maximum)")
        if frames:
            sp.add_argument("--frame", type=int, default=None,
                            help="frame window on a strip adapter (default 1; with the SA-21, `scan` "
                                 "without --frame scans whole pictures like `strip`)")
            sp.add_argument("--frame-shift", type=float, default=0.0, metavar="MM",
                            help="move the frame window along the strip by MM millimetres (positive = later on the strip)")
        else:
            sp.set_defaults(frame=1, frame_shift=0.0)
        sp.add_argument("--negative", action="store_true", default=None,
                        help="colour negative film: the raw scan is the uninverted negative, and NAME_final.tif "
                             "the converted positive (orange mask removed, colour corrected, sRGB). Default: "
                             "detected from the scan (the orange base)")
        sp.add_argument("--positive", dest="negative", action="store_false",
                        help="slide (positive) film: never convert as a negative")
        sp.add_argument("--autofocus", action=argparse.BooleanOptionalAction, default=af_default,
                        help=f"autofocus on the frame centre first (default: {'on' if af_default else 'off'}; "
                             "otherwise the lens stays where it is)")
        sp.add_argument("--meter", action=argparse.BooleanOptionalAction, default=True,
                        help="meter exposure from a quick low-res scan so highlights don't clip (default: on; "
                             "skipped with --exposure, --ae or --aewb)")
        sp.add_argument("--focus", type=int, help="set an explicit focus position")
        sp.add_argument("--exposure", type=float, nargs=3, metavar=("R", "G", "B"), help="per-channel exposure (default 1200 1200 1000)")
        sp.add_argument("--exposure-ev", type=float, default=0.0, metavar="EV",
                        help="adjust the metered (or given) exposure by -3..+3 stops (default 0)")
        sp.add_argument("--rotate", type=int, choices=(0, 90, 180, 270), default=0, help="rotate output clockwise")

    pv = sub.add_parser("preview", parents=[common], help="fast low-resolution 8-bit preview (PNG)")
    scan_opts(pv, None, False)
    pv.add_argument("--stretch", action="store_true", help="per-channel auto-levels instead of a plain gamma rendering")
    pv.set_defaults(func=cmd_preview)

    sc = sub.add_parser("scan", parents=[common], help="full scan to TIFF (16-bit by default)")
    scan_opts(sc, None, True)
    full_scan_opts(sc)
    sc.set_defaults(func=cmd_scan)

    st = sub.add_parser("strip", parents=[common],
                        help="whole pictures from a film strip (SA-21): finds the pictures and joins scan windows")
    scan_opts(st, None, True, frames=False)
    full_scan_opts(st, ae=False)
    st.add_argument("--pictures", type=str, help="comma-separated picture numbers to scan (default: all)")
    st.add_argument("--survey-only", action="store_true", help="only find the pictures (writes <name>_survey.png)")
    st.add_argument("--survey-dpi", type=int, default=None, help="resolution of the finding pass (default max/10)")
    st.add_argument("--margin", type=float, default=0.5, metavar="MM",
                    help="extra film to keep beyond each end of a picture (default 0.5 mm)")
    st.set_defaults(func=cmd_strip)

    gu = sub.add_parser("gui", parents=[common], help="open the scanner app in your web browser (local only)")
    gu.add_argument("--folder", default=".", help="where scans are saved (default: the current folder)")
    gu.add_argument("--port", type=int, default=0, help="port on 127.0.0.1 (default: any free one)")
    gu.add_argument("--no-browser", action="store_true", help="don't open the browser, just print the address")
    gu.set_defaults(func=cmd_gui)

    pr = sub.add_parser("process", help="dust removal and colour correction on an existing scan")
    pr.add_argument("input", help="linear RGB TIFF from 'scan' (infrared read from <input>_ir.tif)")
    pr.add_argument("--ir", help="infrared TIFF (default: <input>_ir.tif)")
    pr.add_argument("-o", "--out", help="output TIFF (default: <input>_final.tif)")
    pr.add_argument("--dust", action=argparse.BooleanOptionalAction, default=True, help="infrared dust removal (default: on)")
    pr.add_argument("--color", action=argparse.BooleanOptionalAction, default=True, help="colour correction (default: on)")
    pr.add_argument("--negative", action="store_true", default=None,
                    help="the scan is a colour negative: remove the orange mask and invert (default: from the "
                         "scan's description, else detected from the orange base)")
    pr.add_argument("--positive", dest="negative", action="store_false", help="never convert as a negative")
    pr.add_argument("--proof", dest="jpeg_proof", action="store_true", help="also write an 8-bit PNG proof of the result")
    pr.add_argument("-v", "--verbose", action="store_true", help=argparse.SUPPRESS)
    process_opts(pr)
    pr.set_defaults(func=cmd_process)
    return p


def full_scan_opts(sc, ae: bool = True) -> None:
    """Options for full scans (scan and strip); `ae` adds the scanner's auto-exposure options."""
    sc.add_argument("--depth", choices=("8", "max"), default="max", help="8-bit or the scanner's full depth stored as 16-bit (default)")
    sc.add_argument("--infrared", action="store_true", help="also capture the infrared channel to <name>_ir.tif")
    sc.add_argument("--samples", type=int, default=1, choices=(1, 2, 4, 8, 16), help="multi-sampling passes")
    if ae:
        sc.add_argument("--ae", action="store_true", help="scanner auto-exposure before scanning")
        sc.add_argument("--aewb", action="store_true", help="scanner auto-exposure with white balance")
    sc.add_argument("--proof", dest="jpeg_proof", action="store_true", help="also write a gamma-corrected 8-bit PNG proof")
    sc.add_argument("--dust", action="store_true",
                    help="infrared dust removal into <name>_final.tif (implies --infrared)")
    sc.add_argument("--color", action="store_true",
                    help="automatic colour / fade correction into <name>_final.tif (16-bit sRGB); "
                         "also meters each channel separately")
    sc.add_argument("--meter-balance", action=argparse.BooleanOptionalAction, default=None,
                    help="meter each colour channel separately so all use the full range (default: on with --color)")
    process_opts(sc)


def process_opts(sp) -> None:
    """Dust and colour options, shared by scan, strip and process."""
    sp.add_argument("--sensitivity", type=float, default=1.0,
                    help="dust detection sensitivity: above 1 catches fainter marks, below 1 is more cautious (default 1)")
    sp.add_argument("--save-mask", action="store_true", help="also write the dust mask as <name>_final_mask.png")
    sp.add_argument("--strength", type=float, default=1.0,
                    help="colour: midtone balance strength, 0 = levels only, 1 = full (default 1)")
    sp.add_argument("--saturation", type=float, default=1.0, help="colour: saturation, 1 = unchanged (default 1)")


# Commands that run long enough for the computer to idle-sleep (real 2026-12-12: macOS
# slept 27 minutes mid-strip): they keep it awake while they run.
AWAKE_COMMANDS = ("preview", "scan", "strip", "process")


def main(argv=None) -> int:
    """Run the command line; returns the exit code (see the module docstring)."""
    args = make_parser().parse_args(argv)
    if getattr(args, "dust", False):  # dust removal needs the infrared channel
        args.infrared = True
    setup_logging(args)
    try:
        if args.command in AWAKE_COMMANDS and not getattr(args, "simulate", False):
            from .awake import keep_awake
            with keep_awake(args.command):
                return args.func(args)
        return args.func(args)
    except NoFilmError as e:
        log.error("No film: %s", e)
        return 3
    except (CoolscanError, TransportError) as e:
        log.error("Error: %s", e)
        if not getattr(args, "trace", None):
            log.error("Re-run with --trace trace.log to capture the full USB conversation.")
        return 2
    except KeyboardInterrupt:
        return 130
