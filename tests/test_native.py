"""The native (C++) engine must match the Python one on the simulator, byte for byte.

Skipped when the native tool isn't built (`make -C native`).
"""
import os
import subprocess
import sys

import numpy as np
import pytest
import tifffile
from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NATIVE = os.path.join(ROOT, "native", "build", "coolscan-native")

pytestmark = pytest.mark.skipif(not os.path.exists(NATIVE), reason="native engine not built")


def load(path):
    return tifffile.imread(path) if path.endswith(".tif") else np.asarray(Image.open(path))


@pytest.mark.parametrize("name,args", [
    ("prev.png", ["preview", "--simulate"]),
    ("prev90.png", ["preview", "--simulate", "--dpi", "725", "--rotate", "90"]),
    ("scan.tif", ["scan", "--simulate", "--dpi", "725", "--infrared", "--proof"]),
    ("odd8.tif", ["scan", "--simulate", "--dpi", "263", "--depth", "8", "--no-autofocus"]),
    ("ms.tif", ["scan", "--simulate", "--dpi", "1450", "--samples", "4", "--exposure", "900", "900", "800"]),
    ("dark.tif", ["scan", "--simulate", "--dpi", "580", "--sim-brightness", "0.3", "--rotate", "270"]),
    ("dc.tif", ["scan", "--simulate", "--dpi", "725", "--dust", "--color", "--proof", "--save-mask"]),
])
def test_native_matches_python(tmp_path, name, args):
    py, cc = tmp_path / ("py_" + name), tmp_path / ("cc_" + name)
    r1 = subprocess.run([sys.executable, "-m", "coolscan"] + args + ["-o", str(py)], cwd=ROOT,
                        capture_output=True, text=True)
    r2 = subprocess.run([NATIVE] + args + ["-o", str(cc)], capture_output=True, text=True)
    assert r1.returncode == 0, r1.stderr
    assert r2.returncode == 0, r2.stderr
    outputs = [p for p in os.listdir(tmp_path) if p.startswith("py_")]
    assert outputs
    for p in outputs:
        a, b = load(str(tmp_path / p)), load(str(tmp_path / ("cc_" + p[3:])))
        assert a.shape == b.shape and a.dtype == b.dtype, p
        if "_final" in p:   # processed: float rounding may differ by one step
            assert np.abs(a.astype(int) - b.astype(int)).max() <= 1, p
        else:
            assert np.array_equal(a, b), p
        if p.endswith(".tif"):
            da = tifffile.TiffFile(str(tmp_path / p)).pages[0].description
            db = tifffile.TiffFile(str(tmp_path / ("cc_" + p[3:]))).pages[0].description
            assert da == db


# ---------------------------------------------------------------- processing

def _scenes():
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from test_color import fade, scene
    from test_dust import synthetic_frame
    from test_negative import bw_negative, sunset_slide, synthetic_negative

    rgb, ir, *_ = synthetic_frame()
    img, mount, _ = scene()
    neg, _ = synthetic_negative()
    clipped = bw_negative(clear_rows=30)
    clipped[:40] = 65535
    return {
        "slide_dust": (rgb, ir, []),                       # IR dust removal + colour
        "faded": (fade(img, mount), None, ["--no-dust"]),  # colour correction from RGB alone
        "colour_negative": (neg, None, ["--no-dust"]),
        "bw_negative": (bw_negative(), None, []),          # marks + B&W conversion
        "bw_clipped_gate": (clipped, None, []),
        "sunset_slide": (sunset_slide(), None, ["--no-dust"]),  # orange, but a slide
        "forced_negative": (neg, None, ["--no-dust", "--negative"]),
        "forced_positive": (neg, None, ["--no-dust", "--positive"]),
    }


SCENES = ["slide_dust", "faded", "colour_negative", "bw_negative", "bw_clipped_gate", "sunset_slide",
          "forced_negative", "forced_positive"]


@pytest.mark.parametrize("name", SCENES)
def test_native_process_matches_python(tmp_path, name):
    rgb, ir, extra = _scenes()[name]
    raw = tmp_path / "scan.tif"
    tifffile.imwrite(str(raw), rgb, photometric="rgb", resolution=(2900, 2900), resolutionunit="INCH",
                     description="test scan; 2900 dpi")
    if ir is not None:
        tifffile.imwrite(str(tmp_path / "scan_ir.tif"), ir, photometric="minisblack")
    outs = {}
    for tag, cmd in (("py", [sys.executable, "-m", "coolscan"]), ("cc", [NATIVE])):
        out = tmp_path / f"{tag}.tif"
        r = subprocess.run(cmd + ["process", str(raw), "-o", str(out), "--save-mask", "--proof"] + extra,
                           cwd=ROOT, capture_output=True, text=True)
        assert r.returncode == 0, r.stdout + r.stderr
        text = r.stdout + r.stderr
        detected = ("bw" if "Black-and-white negative film detected" in text else
                    "colour" if "Colour negative film detected" in text else "-")
        outs[tag] = (out, detected)
    (a_path, a_film), (b_path, b_film) = outs["py"], outs["cc"]
    assert a_film == b_film
    a, b = tifffile.imread(str(a_path)), tifffile.imread(str(b_path))
    assert a.shape == b.shape and a.dtype == b.dtype
    assert np.abs(a.astype(int) - b.astype(int)).max() <= 1
    ta, tb = tifffile.TiffFile(str(a_path)).pages[0], tifffile.TiffFile(str(b_path)).pages[0]
    assert ta.description == tb.description
    assert (34675 in ta.tags) == (34675 in tb.tags)        # sRGB profile (not on greyscale)
    for suffix in ("_mask.png", "_proof.png"):
        pa, pb = str(a_path)[:-4] + suffix, str(b_path)[:-4] + suffix
        assert os.path.exists(pa) == os.path.exists(pb), suffix
        if os.path.exists(pa):
            ma, mb = load(pa).astype(int), load(pb).astype(int)
            if suffix == "_mask.png":
                assert (ma != mb).mean() < 1e-4, "masks differ"
            else:
                assert np.abs(ma - mb).max() <= 1


def test_native_process_refuses_like_python(tmp_path):
    """Missing infrared for colour film; --no-color on a negative; nothing to do."""
    rgb, _ = _scenes()["colour_negative"][:2]
    raw = tmp_path / "neg.tif"
    tifffile.imwrite(str(raw), rgb, photometric="rgb")
    for args in (["process", str(raw)], ["process", str(raw), "--no-dust", "--no-color", ],
                 ["process", str(raw), "--no-dust", "--no-color", "--negative"]):
        py = subprocess.run([sys.executable, "-m", "coolscan"] + args, cwd=ROOT, capture_output=True, text=True)
        cc = subprocess.run([NATIVE] + args, capture_output=True, text=True)
        assert py.returncode == cc.returncode == 2, (args, py.stderr, cc.stderr)
