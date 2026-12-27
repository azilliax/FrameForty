"""The native (C++) engine must match the Python one on the simulator, byte for byte.

Skipped when the native tool isn't built (`make -C native`, or `native/windows/build.cmd` on Windows).
"""
import os
import re
import subprocess
import sys

import numpy as np
import pytest
import tifffile
from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NATIVE = os.path.join(ROOT, "native", "build", "coolscan-native")
if sys.platform == "win32":  # native\windows\build.cmd
    NATIVE = os.path.join(ROOT, "native", "build", "windows", "coolscan-native.exe")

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
    ("ev.tif", ["scan", "--simulate", "--dpi", "725", "--exposure-ev", "-1.5"]),
    ("evp.png", ["preview", "--simulate", "--exposure-ev", "0.5"]),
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
    """Missing infrared for colour film; nothing to do (--no-dust --no-color, also with --negative)."""
    rgb, _ = _scenes()["colour_negative"][:2]
    raw = tmp_path / "neg.tif"
    tifffile.imwrite(str(raw), rgb, photometric="rgb")
    for args in (["process", str(raw)], ["process", str(raw), "--no-dust", "--no-color", ],
                 ["process", str(raw), "--no-dust", "--no-color", "--negative"]):
        py = subprocess.run([sys.executable, "-m", "coolscan"] + args, cwd=ROOT, capture_output=True, text=True)
        cc = subprocess.run([NATIVE] + args, capture_output=True, text=True)
        assert py.returncode == cc.returncode == 2, (args, py.stderr, cc.stderr)


def test_native_process_refuses_finished_picture_like_python(tmp_path):
    """A finished picture (FrameForty can save only that, as NAME.tif) isn't processed again:
    a negative would be converted twice."""
    rgb, _ = _scenes()["colour_negative"][:2]
    raw = tmp_path / "neg.tif"
    tifffile.imwrite(str(raw), rgb, photometric="rgb")
    done = subprocess.run([NATIVE, "process", str(raw), "--no-dust"], capture_output=True, text=True)
    assert done.returncode == 0, done.stderr
    final = str(tmp_path / "neg_final.tif")
    for cmd in ([sys.executable, "-m", "coolscan"], [NATIVE]):
        p = subprocess.run(cmd + ["process", final, "--no-dust"], cwd=ROOT, capture_output=True, text=True)
        assert p.returncode == 2 and "already a finished picture" in p.stderr, (cmd, p.stderr)
    assert not (tmp_path / "neg_final_final.tif").exists()


STRIPS = {
    "default": "",
    "ends_in_w4": "last_picture=3860,trail_clear=0",
    "cut_by_end": "last_picture=3940,trail_clear=0",
    "short_lead": "lead_clear=10",
    "overlap20": "overlap12=20",
    "long_leader": "lead_clear=4600,n_pictures=3,last_picture=4060",
    "in_overlap": "lead_clear=3950,overlap12=290,n_pictures=3,last_picture=4060",
    "w5_located": "lead_clear=3950,overlap12=290,n_pictures=3,last_picture=4060,window_gaps=-23:-12:-424:0",
    "mono": "mono=1",
}


def _strip_log(text):
    """The lines that describe the survey, the plan and the joins (timings removed)."""
    keys = ("join at", "picture", "Survey:", "window", "overlap", "detected", "film base")
    out = []
    for line in text.splitlines():
        if "Saved" in line or line.lstrip().startswith("line ") or not any(k in line for k in keys):
            continue
        line = re.sub(r"^(Warning|WARNING|INFO): ", "", line)
        out.append(re.sub(r" ?\(\d+(\.\d+)? s\)", "", line).strip())
    return sorted(out)


@pytest.mark.parametrize("name,extra", [(n, ["--dpi", "580"]) for n in STRIPS] + [
    ("default", ["--dpi", "290"]),
    ("default", ["--dpi", "1450", "--dust", "--color", "--pictures", "2,3", "--proof", "--save-mask"]),
    ("w5_located", ["--dpi", "2900", "--pictures", "3"]),
    ("overlap20", ["--survey-only"]),
    ("default", ["--dpi", "580", "--pictures", "2", "--exposure-ev", "-0.5"]),
])
def test_native_strip_matches_python(tmp_path, name, extra):
    """Whole strips on the simulated SA-21: same survey, plan, joins and files as Python;
    raw pictures identical, processed ones within 1."""
    opts = ["--sim-strip-opts", STRIPS[name]] if STRIPS[name] else []
    logs = {}
    for tag, cmd in (("py", [sys.executable, "-m", "coolscan"]), ("cc", [NATIVE])):
        p = subprocess.run(cmd + ["strip", "--simulate", "--sim-strip"] + opts + extra +
                           ["-o", str(tmp_path / f"{tag}_.tif")], capture_output=True, text=True, cwd=ROOT)
        assert p.returncode == 0, p.stdout + p.stderr
        logs[tag] = re.sub(r" in [0-9.]+ s", "", p.stdout + p.stderr)
    assert _strip_log(logs["cc"]) == _strip_log(logs["py"])
    files = sorted(f.name[3:] for f in tmp_path.glob("py_*"))
    assert files and files == sorted(f.name[3:] for f in tmp_path.glob("cc_*"))
    assert ("_survey.png" in files) and (("_1.tif" in files) != ("--survey-only" in extra or "--pictures" in extra))
    for f in files:
        a, b = load(str(tmp_path / f"py_{f}")), load(str(tmp_path / f"cc_{f}"))
        assert a.shape == b.shape, f
        assert np.abs(a.astype(int) - b.astype(int)).max() <= (1 if "final" in f else 0), f


def test_native_scan_with_sa21_scans_the_strip(tmp_path):
    p = subprocess.run([NATIVE, "scan", "--simulate", "--sim-strip", "--dpi", "290", "--pictures", "1",
                        "-o", str(tmp_path / "s.tif")], capture_output=True, text=True, cwd=ROOT)
    assert p.returncode == 0, p.stderr
    assert "scanning every picture on the strip" in p.stderr
    assert (tmp_path / "s_survey.png").exists() and (tmp_path / "s_1.tif").exists()
