# SPDX-License-Identifier: GPL-2.0-only
"""Reference set: the offline pipeline's results on the real scans, frozen for regression checks.

    python tools/reference.py build [--only TEXT]   # record (overwrites)
    python tools/reference.py check [--only TEXT]   # rerun and compare
    python tools/reference.py check --native        # the native (C++) engine against it

Every raw scan found here (NAME.tif, not *_final / *_ir / proofs) is run through
`coolscan process` (dust + colour, film type auto-detected), and the reference keeps:
the film type, the true film type (`TRUTH`, checked by eye on the real film), a 1/16-size
thumbnail of NAME_final.tif, the dust-mask fraction and the processing description.

`check` compares with tolerances, not bit for bit, so a port to another language (or a
changed library) can be held to it: same film type; thumbnail mean difference <= 1% and
99th percentile <= 5% of full scale; mask fraction within 20% (or 0.1 point).

Strip joins need the scanner and aren't covered here (the simulator tests cover them).
The reference data (reference/*.npz, manifest.json) stays out of git, like the scans.
"""
from __future__ import annotations

import argparse
import glob
import io
import json
import os
import sys
import tempfile
import time
from contextlib import redirect_stdout

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)

from coolscan import cli  # noqa: E402

REF = os.path.join(ROOT, "reference")
NATIVE = os.path.join(ROOT, "native", "build", "coolscan-native")
if sys.platform == "win32":  # native\windows\build.cmd
    NATIVE = os.path.join(ROOT, "native", "build", "windows", "coolscan-native.exe")
USE_NATIVE = False
THUMB = 16
SKIP = ("_final", "_ir", "_proof", "_mask", "_survey")

# Film types as seen on the real film (2026-12-09 to 2026-12-12).
SLIDES = {"batch.tif", "batch2900.tif", "full2.tif", "full2_clean.tif", "full3.tif",
          "perline.tif", "perline2900.tif"}


def truth(rel: str) -> str:
    """The real film type of scan `rel`: "positive", "bw" or "colour"."""
    if rel in SLIDES:
        return "positive"
    if rel.startswith(("bw/", "bw_rev/")):
        return "bw"
    return "colour"


def raw_scans(only: str | None = None) -> list[str]:
    """Raw scans in the repository folder and one level down (paths relative to it)."""
    out = []
    for f in sorted(glob.glob(os.path.join(ROOT, "*.tif")) + glob.glob(os.path.join(ROOT, "*", "*.tif"))):
        rel = os.path.relpath(f, ROOT)
        if rel.startswith("reference/") or any(s in os.path.basename(rel) for s in SKIP):
            continue
        if only and only not in rel:
            continue
        out.append(rel)
    return out


def thumb(img: np.ndarray, k: int = THUMB) -> np.ndarray:
    """1/k-size thumbnail (block means, float32), always H x W x C."""
    img = img.astype(np.float32)
    if img.ndim == 2:
        img = img[..., None]
    h, w = img.shape[0] // k, img.shape[1] // k
    return img[:h * k, :w * k].reshape(h, k, w, k, -1).mean(axis=(1, 3))


def run(rel: str) -> dict:
    """Process one scan (Python, or the native engine with --native) and summarise the result."""
    import tifffile
    from PIL import Image

    src = os.path.join(ROOT, rel)
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, "out.tif")
        args = ["process", src, "-o", out, "--save-mask"]
        base = os.path.splitext(src)[0]
        if os.path.exists(base + "_ir.tif"):
            args += ["--ir", base + "_ir.tif"]
        log = io.StringIO()
        t0 = time.time()
        if USE_NATIVE:
            import subprocess

            def call(a):
                p = subprocess.run([NATIVE] + a, capture_output=True, text=True)
                log.write(p.stdout + p.stderr)
                return p.returncode
        else:
            def call(a):
                with redirect_stdout(log):
                    return cli.main(a)
        rc = call(args)
        if rc == 2 and "_ir" not in " ".join(args):   # no infrared: colour film without dust removal
            rc = call(args + ["--no-dust"])
        if rc != 0:
            raise RuntimeError(f"process failed ({rc}): {log.getvalue()[-500:]}")
        img = tifffile.imread(out)
        desc = tifffile.TiffFile(out).pages[0].description or ""
        mpath = os.path.join(tmp, "out_mask.png")
        mask = float((np.asarray(Image.open(mpath)) > 0).mean()) if os.path.exists(mpath) else 0.0
    text = log.getvalue()
    film = ("bw" if "Black-and-white negative" in text or img.ndim == 2 else
            "colour" if "Negative conversion" in text else "positive")
    return dict(film=film, thumb=thumb(img), full=65535.0 if img.dtype == np.uint16 else 255.0,
                mask=mask, desc=desc, seconds=time.time() - t0, shape=list(img.shape))


def key(rel: str) -> str:
    """File name (without .npz) of a scan's thumbnail in reference/."""
    return rel.replace("/", "__").replace(".tif", "")


def build(only: str | None) -> int:
    """Record the reference; returns 1 if any scan's film type is detected wrongly."""
    os.makedirs(REF, exist_ok=True)
    mpath = os.path.join(REF, "manifest.json")
    manifest = json.load(open(mpath)) if os.path.exists(mpath) else {}
    bad = 0
    for rel in raw_scans(only):
        r = run(rel)
        np.savez_compressed(os.path.join(REF, key(rel) + ".npz"), thumb=r["thumb"].astype(np.float32))
        manifest[rel] = dict(film=r["film"], truth=truth(rel), full=r["full"], mask=r["mask"],
                             desc=r["desc"], shape=r["shape"], built=time.strftime("%Y-%m-%d"))
        flag = "" if r["film"] == truth(rel) else f"   <-- WRONG, really {truth(rel)}"
        bad += bool(flag)
        print(f"{rel:32s} {r['film']:8s} mask {r['mask'] * 100:5.2f}%  {r['seconds']:5.1f} s{flag}", flush=True)
        json.dump(manifest, open(mpath, "w"), indent=1)
    print(f"{len(manifest)} scans in the reference" + (f"; {bad} misclassified" if bad else ""))
    return 1 if bad else 0


def check(only: str | None) -> int:
    """Compare against the reference; returns 1 if any scan differs, 2 if there is none."""
    mpath = os.path.join(REF, "manifest.json")
    if not os.path.exists(mpath):
        print("No reference yet: run `build` first.", file=sys.stderr)
        return 2
    manifest = json.load(open(mpath))
    fails = 0
    for rel, ref in manifest.items():
        if only and only not in rel:
            continue
        if not os.path.exists(os.path.join(ROOT, rel)):
            print(f"{rel:32s} MISSING (scan not here)")
            continue
        try:
            r = run(rel)
        except RuntimeError as e:
            # A dust-cleaned file from the early Python tools (full2_clean.tif): `process`
            # refuses finished pictures since 2026-12-12, so there's nothing to compare.
            if "already a finished picture" not in str(e):
                raise
            print(f"{rel:32s} skipped (already a finished picture)")
            continue
        old = np.load(os.path.join(REF, key(rel) + ".npz"))["thumb"]
        problems = []
        if r["film"] != ref["film"]:
            problems.append(f"film {r['film']} (was {ref['film']})")
        if r["film"] != ref["truth"]:
            problems.append(f"really {ref['truth']}")
        if r["thumb"].shape != old.shape:
            problems.append(f"size {r['thumb'].shape} (was {old.shape})")
            mean = p99 = float("nan")
        else:
            d = np.abs(r["thumb"] - old) / ref["full"]
            mean, p99 = float(d.mean()), float(np.percentile(d, 99))
            if mean > 0.01 or p99 > 0.05:
                problems.append(f"picture differs (mean {mean * 100:.2f}%, p99 {p99 * 100:.2f}%)")
        if abs(r["mask"] - ref["mask"]) > max(0.2 * ref["mask"], 0.001):
            problems.append(f"mask {r['mask'] * 100:.2f}% (was {ref['mask'] * 100:.2f}%)")
        fails += bool(problems)
        print(f"{rel:32s} {'FAIL ' + '; '.join(problems) if problems else 'ok'}"
              f"  (diff mean {mean * 100:.2f}%, p99 {p99 * 100:.2f}%; {r['seconds']:.0f} s)", flush=True)
    print("all match" if not fails else f"{fails} differ")
    return 1 if fails else 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("action", choices=("build", "check"))
    ap.add_argument("--only", help="only scans whose path contains this")
    ap.add_argument("--native", action="store_true", help="run the native engine (native/build/coolscan-native)")
    a = ap.parse_args(argv)
    if a.native:
        global USE_NATIVE
        if a.action == "build":
            ap.error("the reference is built with the Python engine")
        USE_NATIVE = True
    return build(a.only) if a.action == "build" else check(a.only)


if __name__ == "__main__":
    sys.exit(main())
