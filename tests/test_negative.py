import numpy as np
import tifffile

from coolscan import cli
from coolscan.color import correct_color
from coolscan.negative import film_base, invert

BASE = np.array([56500.0, 28300.0, 15850.0])  # real orange mask, LS-40 strip scan 2026-12-12


def synthetic_negative(clear_rows=60, h=600, w=800, seed=0):
    """A negative of a known scene: left half neutral grey steps, right half a red patch
    on grey; clear film rows top and bottom; an opaque adapter edge on each side."""
    rng = np.random.default_rng(seed)
    scene = np.full((h, w, 3), 0.18)
    for i in range(6):  # neutral steps, 0.02 .. 0.9
        scene[:, i * w // 12:(i + 1) * w // 12] = 0.02 * (45 ** (i / 5))
    scene[h // 4:3 * h // 4, 3 * w // 4:] = (0.5, 0.08, 0.06)   # red
    gamma = np.array([0.62, 0.6, 0.58])
    dens = gamma * -np.log10(np.clip(scene, 1e-4, None) / 0.9)  # 0.9 (white) -> 0 above fog
    dens = dens.max() - dens                                    # bright scene = dense film
    neg = BASE * 10 ** (-dens)
    neg[:clear_rows] = BASE
    neg[h - clear_rows:] = BASE
    neg[:, :30] = 300
    neg[:, w - 25:] = 300                                       # adapter edges
    neg *= 1 + 0.01 * rng.standard_normal(neg.shape)
    return np.clip(neg, 0, 65535).astype(np.uint16), scene


def test_film_base_from_clear_rows():
    neg, _ = synthetic_negative()
    base, n = film_base(neg)
    assert n >= 100
    assert np.allclose(base, BASE, rtol=0.01)


def test_film_base_fallback_without_clear_rows():
    neg, _ = synthetic_negative(clear_rows=0)
    base, n = film_base(neg)
    assert n == 0
    assert np.all(base <= BASE * 1.03) and np.all(base > BASE * 0.3)


def test_inversion_is_neutral_and_ordered():
    neg, scene = synthetic_negative()
    pos, res = invert(neg)
    assert pos[:, :20].max() == 0 and pos[:, -15:].max() == 0   # adapter stays black
    out, _ = correct_color(pos)
    o = out.astype(float)
    h, w = scene.shape[:2]
    steps = [o[h // 2, int((i + 0.5) * w / 12)] for i in range(6)]
    for v in steps[2:]:    # the grey steps come out grey (the two darkest sit at the black point)
        assert (v.max() - v.min()) / v.mean() < 0.06
    lum = [v.mean() for v in steps]
    assert all(b > a for a, b in zip(lum, lum[1:]))           # and in the right order
    red = o[h // 2, int(0.9 * w)]
    assert red[0] > 1.5 * red[1] and red[0] > 1.5 * red[2]   # red stays red


def test_scan_negative_writes_raw_and_converted(tmp_path):
    out = tmp_path / "neg.tif"
    assert cli.main(["scan", "--simulate", "--dpi", "290", "--negative", "-o", str(out)]) == 0
    raw = tifffile.TiffFile(str(out))
    assert "colour negative film, uninverted" in raw.pages[0].description
    final = tmp_path / "neg_final.tif"
    assert final.exists()
    with tifffile.TiffFile(str(final)) as tf:
        assert "negative converted" in tf.pages[0].description
    # process recognises it from the description
    assert cli.main(["process", str(out), "--no-dust", "-o", str(tmp_path / "again.tif")]) == 0
    assert (tmp_path / "again.tif").exists()
