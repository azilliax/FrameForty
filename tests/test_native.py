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
        assert np.array_equal(a, b), p
        if p.endswith(".tif"):
            da = tifffile.TiffFile(str(tmp_path / p)).pages[0].description
            db = tifffile.TiffFile(str(tmp_path / ("cc_" + p[3:]))).pages[0].description
            assert da == db
