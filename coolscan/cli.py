"""Command-line test tool for Nikon Coolscan USB film scanners."""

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
from .metering import clipped_fraction, meter_exposure
from .protocol import Coolscan, CoolscanError, NoFilmError, ScanSettings
from .transport import TransportError

log = logging.getLogger("coolscan")


def setup_logging(args) -> None:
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
    if args.simulate:
        from .simulator import SimulatedLS40

        transport = SimulatedLS40(film=not args.sim_no_film, n_frames=args.sim_frames, brightness=args.sim_brightness)
        poll = 0.01
    else:
        from .transport import UsbTransport

        transport = UsbTransport(trace=bool(args.trace) or args.verbose)
        poll = 1.0
    cs = Coolscan(transport, poll_s=poll)
    try:
        cs.open()
        yield cs
    finally:
        cs.close()


# ---------------------------------------------------------------------- commands
def cmd_devices(args) -> int:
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
    with open_scanner(args) as cs:
        i = cs.info
        print(f"Scanner       : {i.vendor} {i.product} (firmware {i.revision}), model {i.model}")
        print(f"Bit depth     : up to {i.maxbits} bits per channel")
        print(f"Resolution X  : optical {i.resx_optical}, {i.resx_min}-{i.resx_max} dpi")
        print(f"Resolution Y  : optical {i.resy_optical}, {i.resy_min}-{i.resy_max} dpi")
        print(f"Scan area     : {i.boundaryx} x {i.boundaryy} px at {i.resx_max} dpi "
              f"({i.boundaryx * i.unit_mm:.1f} x {i.boundaryy * i.unit_mm:.1f} mm)")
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
    def run(args) -> int:
        with open_scanner(args) as cs:
            getattr(cs, action)()
            cs.scanner_ready()
            print(f"{action}: done")
        return 0
    return run


def build_settings(args, preview: bool) -> ScanSettings:
    s = ScanSettings(
        preview=preview,
        negative=args.negative,
        infrared=getattr(args, "infrared", False),
        samples_per_scan=getattr(args, "samples", 1),
        frame=args.frame,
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


def run_scan(cs: Coolscan, s: ScanSettings, args):
    i = cs.info
    if not s.preview:
        s.depth = 8 if args.depth == "8" else i.maxbits
    if args.meter and not (args.exposure or s.ae or s.aewb):
        s.exposure_rgb = meter_exposure(cs, s)
        s.exposure = 1.0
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
        for y in range(g.height):
            raw = cs.read_line(g, s)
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
    log.info("Scan finished in %.1f s", time.monotonic() - t0)
    full = 65535 if g.bytes_per_pixel == 2 else 255
    clip = clipped_fraction(img, full)
    msg = "Clipped highlights: R %.2f%%, G %.2f%%, B %.2f%%" % tuple(100 * c for c in clip)
    (log.warning if max(clip) > 0.005 else log.info)(msg + (" - consider a lower --exposure" if max(clip) > 0.005 else ""))
    return img, g


def _out_paths(out: str):
    base, ext = os.path.splitext(out)
    return base, ext.lower()


def cmd_preview(args) -> int:
    with open_scanner(args) as cs:
        s = build_settings(args, preview=True)
        img, g = run_scan(cs, s, args)
    rgb, _ = split_rgb_ir(img)
    if args.rotate:
        rgb = np.rot90(rgb, k=-args.rotate // 90)
    write_png(args.out, auto_levels_8bit(rgb) if args.stretch else gamma_8bit(rgb, 255))
    print(f"Saved preview: {args.out} ({rgb.shape[1]} x {rgb.shape[0]})")
    return 0


def cmd_scan(args) -> int:
    with open_scanner(args) as cs:
        s = build_settings(args, preview=False)
        img, g = run_scan(cs, s, args)
        info = cs.info
    rgb, ir = split_rgb_ir(img)
    if args.rotate:
        k = -args.rotate // 90
        rgb = np.rot90(rgb, k=k)
        ir = np.rot90(ir, k=k) if ir is not None else None
    base, ext = _out_paths(args.out)
    desc = f"{info.vendor} {info.product} fw {info.revision}; {g.real_resx} dpi; {g.real_depth}-bit; " \
           f"{'negative' if s.negative else 'positive'}; exposure {g.exposure}"
    write_tiff(args.out, np.ascontiguousarray(rgb), dpi=g.real_resx, description=desc)
    print(f"Saved scan: {args.out} ({rgb.shape[1]} x {rgb.shape[0]}, {rgb.dtype})")
    if ir is not None:
        ir_path = f"{base}_ir{ext or '.tif'}"
        write_tiff(ir_path, np.ascontiguousarray(ir), dpi=g.real_resx, description=desc + "; infrared")
        print(f"Saved infrared: {ir_path}")
    if args.jpeg_proof:
        proof = f"{base}_proof.png"
        write_png(proof, gamma_8bit(rgb, 65535 if rgb.dtype == np.uint16 else 255))
        print(f"Saved quick-look proof: {proof}")
    if args.dust:
        clean_and_save(rgb, ir, f"{base}_clean{ext or '.tif'}", dpi=g.real_resx, description=desc,
                       sensitivity=args.sensitivity, save_mask=args.save_mask, proof=args.jpeg_proof)
    return 0


def clean_and_save(rgb, ir, out_path, dpi=None, description="", sensitivity=1.0,
                   save_mask=False, proof=False) -> float:
    """Run IR dust removal and write the cleaned TIFF (plus optional mask / proof). Returns masked fraction."""
    from .dust import DustParams, remove_dust

    t0 = time.time()
    cleaned, res = remove_dust(rgb, ir, DustParams.for_sensitivity(sensitivity))
    base, _ = _out_paths(out_path)
    write_tiff(out_path, np.ascontiguousarray(cleaned), dpi=dpi,
               description=(description + "; " if description else "") + "infrared dust removal")
    print(f"Dust removal: {res.fraction * 100:.2f}% of the film area corrected in {time.time() - t0:.1f} s")
    print(f"Saved cleaned scan: {out_path}")
    if save_mask:
        mask_path = f"{base}_mask.png"
        write_png(mask_path, (res.mask * 255).astype(np.uint8))
        print(f"Saved dust mask: {mask_path}")
    if proof:
        proof_path = f"{base}_proof.png"
        write_png(proof_path, gamma_8bit(cleaned, 65535 if cleaned.dtype == np.uint16 else 255))
        print(f"Saved quick-look proof: {proof_path}")
    return res.fraction


def cmd_clean(args) -> int:
    import tifffile

    base, ext = _out_paths(args.input)
    ir_path = args.ir or f"{base}_ir{ext or '.tif'}"
    if not os.path.exists(ir_path):
        print(f"Error: infrared file {ir_path} not found (scan with --infrared, or pass --ir).", file=sys.stderr)
        return 2
    rgb = tifffile.imread(args.input)
    ir = tifffile.imread(ir_path)
    if rgb.ndim != 3 or rgb.shape[2] < 3:
        print(f"Error: {args.input} is not an RGB image.", file=sys.stderr)
        return 2
    rgb = rgb[..., :3]
    if ir.ndim == 3:
        ir = ir[..., 0]
    if rgb.shape[:2] != ir.shape:
        print(f"Error: image {rgb.shape[1]}x{rgb.shape[0]} and infrared {ir.shape[1]}x{ir.shape[0]} differ in size.",
              file=sys.stderr)
        return 2
    out = args.out or f"{base}_clean{ext or '.tif'}"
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
    clean_and_save(rgb, ir, out, dpi=dpi, description=desc, sensitivity=args.sensitivity,
                   save_mask=args.save_mask, proof=args.jpeg_proof)
    return 0


# ---------------------------------------------------------------------- parser
def make_parser() -> argparse.ArgumentParser:
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--trace", metavar="FILE", help="write a full USB/protocol trace to FILE")
    common.add_argument("-v", "--verbose", action="store_true", help="show debug output")
    common.add_argument("--simulate", action="store_true", help="use the built-in simulated LS-40 (no hardware)")
    common.add_argument("--sim-no-film", action="store_true", help=argparse.SUPPRESS)
    common.add_argument("--sim-frames", type=int, default=1, help=argparse.SUPPRESS)
    common.add_argument("--sim-brightness", type=float, default=1.6, help=argparse.SUPPRESS)

    p = argparse.ArgumentParser(prog="coolscan", description="Test tool for Nikon Coolscan IV ED (LS-40) and related USB film scanners.")
    p.add_argument("--version", action="version", version=f"coolscan-test {__version__}")
    sub = p.add_subparsers(dest="command", required=True)

    sub.add_parser("devices", parents=[common], help="list Coolscans visible on USB").set_defaults(func=cmd_devices)
    sub.add_parser("probe", parents=[common], help="identify the scanner and report its capabilities").set_defaults(func=cmd_probe)
    sub.add_parser("eject", parents=[common], help="eject film / slide").set_defaults(func=cmd_simple("eject"))
    sub.add_parser("load", parents=[common], help="load film (strip adapter / feeder)").set_defaults(func=cmd_simple("load"))
    sub.add_parser("reset", parents=[common], help="reset the scanner mechanics").set_defaults(func=cmd_simple("reset"))

    def scan_opts(sp, default_dpi, af_default):
        sp.add_argument("-o", "--out", required=True, help="output file")
        sp.add_argument("--dpi", type=int, default=default_dpi, help="resolution (rounded to an integer fraction of the maximum)")
        sp.add_argument("--frame", type=int, default=1, help="frame number on a strip adapter (default 1)")
        sp.add_argument("--negative", action="store_true", help="colour negative film")
        sp.add_argument("--autofocus", action=argparse.BooleanOptionalAction, default=af_default,
                        help=f"autofocus on the frame centre first (default: {'on' if af_default else 'off'}; "
                             "otherwise the lens stays where it is)")
        sp.add_argument("--meter", action=argparse.BooleanOptionalAction, default=True,
                        help="meter exposure from a quick low-res scan so highlights don't clip (default: on; "
                             "skipped with --exposure, --ae or --aewb)")
        sp.add_argument("--focus", type=int, help="set an explicit focus position")
        sp.add_argument("--exposure", type=float, nargs=3, metavar=("R", "G", "B"), help="per-channel exposure (default 1200 1200 1000)")
        sp.add_argument("--rotate", type=int, choices=(0, 90, 180, 270), default=0, help="rotate output clockwise")

    pv = sub.add_parser("preview", parents=[common], help="fast low-resolution 8-bit preview (PNG)")
    scan_opts(pv, None, False)
    pv.add_argument("--stretch", action="store_true", help="per-channel auto-levels instead of a plain gamma rendering")
    pv.set_defaults(func=cmd_preview)

    sc = sub.add_parser("scan", parents=[common], help="full scan to TIFF (16-bit by default)")
    scan_opts(sc, None, True)
    sc.add_argument("--depth", choices=("8", "max"), default="max", help="8-bit or the scanner's full depth stored as 16-bit (default)")
    sc.add_argument("--infrared", action="store_true", help="also capture the infrared channel to <name>_ir.tif")
    sc.add_argument("--samples", type=int, default=1, choices=(1, 2, 4, 8, 16), help="multi-sampling passes")
    sc.add_argument("--ae", action="store_true", help="scanner auto-exposure before scanning")
    sc.add_argument("--aewb", action="store_true", help="scanner auto-exposure with white balance")
    sc.add_argument("--proof", dest="jpeg_proof", action="store_true", help="also write a gamma-corrected 8-bit PNG proof")
    sc.add_argument("--dust", action="store_true",
                    help="infrared dust removal: also write <name>_clean.tif (implies --infrared)")
    dust_opts(sc)
    sc.set_defaults(func=cmd_scan)

    cl = sub.add_parser("clean", help="infrared dust removal on an existing scan (uses <name>_ir.tif)")
    cl.add_argument("input", help="RGB TIFF from 'scan --infrared'")
    cl.add_argument("--ir", help="infrared TIFF (default: <input>_ir.tif)")
    cl.add_argument("-o", "--out", help="output TIFF (default: <input>_clean.tif)")
    cl.add_argument("--proof", dest="jpeg_proof", action="store_true", help="also write an 8-bit PNG proof of the result")
    cl.add_argument("-v", "--verbose", action="store_true", help=argparse.SUPPRESS)
    dust_opts(cl)
    cl.set_defaults(func=cmd_clean)
    return p


def dust_opts(sp) -> None:
    sp.add_argument("--sensitivity", type=float, default=1.0,
                    help="dust detection sensitivity: above 1 catches fainter marks, below 1 is more cautious (default 1)")
    sp.add_argument("--save-mask", action="store_true", help="also write the dust mask as <name>_clean_mask.png")


def main(argv=None) -> int:
    args = make_parser().parse_args(argv)
    if getattr(args, "dust", False):
        args.infrared = True
    setup_logging(args)
    try:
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
