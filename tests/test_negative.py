"""Negative film: detection, film base, conversion of colour and black-and-white negatives
(coolscan.negative), on synthetic scans modelled on real LS-40 strip scans."""
import numpy as np
import tifffile

from coolscan import cli
from coolscan.color import correct_color
from coolscan.negative import film_base, invert, looks_negative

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


def sunset_slide(h=600, w=800):
    """A slide that is orange almost everywhere, with a near-white sun and highlights."""
    rng = np.random.default_rng(1)
    img = np.empty((h, w, 3))
    img[...] = np.array([0.55, 0.25, 0.08]) * np.linspace(0.3, 1.0, h)[:, None, None]
    img[100:160, 380:440] = (0.97, 0.93, 0.85)  # the sun
    img *= 1 + 0.05 * rng.standard_normal(img.shape)
    img[:, :30] = 0.004
    img[:, w - 25:] = 0.004  # mount
    return np.clip(img * 60000, 0, 65535).astype(np.uint16)


def test_detects_negatives_and_not_an_orange_slide():
    neg, _ = synthetic_negative()
    assert looks_negative(neg)[0]
    assert looks_negative(synthetic_negative(clear_rows=0)[0])[0]  # no clear rows: least dense film
    assert not looks_negative(sunset_slide())[0]


def test_detection_ignores_empty_gate():
    """Real: a strip picture whose margin held empty gate (near white, brighter than any
    film) looked like a slide by its brightest pixels until uniform rows were left out."""
    neg, _ = synthetic_negative(clear_rows=0)
    neg[:40] = 64000  # gate rows
    assert looks_negative(neg)[0]


def test_scan_detects_or_is_told(tmp_path, monkeypatch):
    import coolscan.negative as negmod
    monkeypatch.setattr(negmod, "looks_negative", lambda rgb: (True, "test"))
    out = tmp_path / "auto.tif"
    assert cli.main(["scan", "--simulate", "--dpi", "290", "-o", str(out)]) == 0
    assert (tmp_path / "auto_final.tif").exists()      # detected: converted
    out = tmp_path / "pos.tif"
    assert cli.main(["scan", "--simulate", "--dpi", "290", "--positive", "-o", str(out)]) == 0
    assert not (tmp_path / "pos_final.tif").exists()   # --positive: left alone


def bw_negative(clear_rows=50, h=600, w=800, seed=2, gate=True):
    """A black-and-white negative of grey steps: neutral clear base (with dust specks and
    a falloff across), empty gate above, adapter edges."""
    rng = np.random.default_rng(seed)
    scene = np.empty((h, w))
    for i in range(6):
        scene[:, i * w // 6:(i + 1) * w // 6] = 0.02 * (45 ** (i / 5))
    dens = 0.65 * -np.log10(np.clip(scene, 1e-4, None) / 0.9)
    dens = dens.max() - dens
    lamp = np.array([0.9, 1.0, 0.95]) * 60000
    clear = 0.6 * lamp
    neg = clear * 10 ** (-dens[..., None])
    xs = np.linspace(-1, 1, w)[None, :, None]
    for r0, r1 in ((40, 40 + clear_rows), (h - clear_rows, h)):
        neg[r0:r1] = clear * (1 - 0.12 * xs ** 2)
        specks = rng.random((r1 - r0, w)) > 0.97
        neg[r0:r1][specks] *= 0.45
    if gate:
        neg[:40] = lamp                   # empty gate
    neg[:, :30] = 300
    neg[:, w - 25:] = 300
    neg *= 1 + 0.01 * rng.standard_normal(neg.shape)
    return np.clip(neg, 0, 65535).astype(np.uint16)


def test_bw_negative_detected_and_others_unchanged():
    from coolscan.negative import film_type
    assert film_type(bw_negative())[0] == "bw"
    assert film_type(synthetic_negative()[0])[0] == "colour"
    assert film_type(sunset_slide())[0] == "positive"
    # no clear film and no gate: a B&W negative can't be told from a B&W slide
    assert film_type(bw_negative(clear_rows=0, gate=False))[0] == "positive"


def test_bw_negative_converts_to_ordered_grey(tmp_path):
    raw = tmp_path / "bw.tif"
    tifffile.imwrite(str(raw), bw_negative(), photometric="rgb")
    ir = tmp_path / "bw_ir.tif"
    tifffile.imwrite(str(ir), np.full((600, 800), 30000, np.uint16))
    assert cli.main(["process", str(raw), "-o", str(tmp_path / "out.tif")]) == 0
    out = tifffile.imread(str(tmp_path / "out.tif"))
    assert out.ndim == 2  # greyscale
    steps = [float(np.median(out[300, int((i + 0.5) * 800 / 6) - 10:int((i + 0.5) * 800 / 6) + 10])) for i in range(6)]
    assert all(b > a for a, b in zip(steps[1:], steps[2:]))
    with tifffile.TiffFile(str(tmp_path / "out.tif")) as tf:
        assert "infrared dust removal" not in tf.pages[0].description


def test_bw_with_slanted_strip_end_and_ramps():
    """Real (2026-12-12, B&W frame at the strip's end): the gate plateau (2x clear film),
    then rows part gate, part film (the end isn't cut straight), then picture; clear film
    only at the far end, fading into the picture. Clear film must be the far plateau,
    not the gate or the ramp rows."""
    from coolscan.negative import clear_film_rows, film_type
    neg = bw_negative(clear_rows=30).astype(float)
    lamp = neg[:40].mean(axis=(0, 1))
    h, w = neg.shape[:2]
    neg[40:70] = neg[300:330]              # picture instead of the top clear band
    for i, r in enumerate(range(40, 60)):  # slanted end: gate in a shrinking part of the row
        neg[r, :w - 40 * i - 30] = lamp
    for i, r in enumerate(range(h - 45, h - 30)):  # ramp from picture into the clear end
        neg[r] = neg[r] * (1 - i / 15) + neg[h - 10] * (i / 15)
    neg = np.clip(neg, 0, 65535).astype(np.uint16)
    rows = clear_film_rows(neg.astype(float))
    assert len(rows) >= 20 and rows.min() >= h - 32
    assert film_type(neg)[0] == "bw"


def test_bw_with_clipped_gate_and_no_ir(tmp_path):
    """Real (2026-12-12): exposed for the film, the gate at the strip's end clipped, so it
    was only ~1.4x the clear film and was taken for the film base. And process wanted an
    infrared file, which black-and-white film doesn't use."""
    from coolscan.negative import film_base, film_type
    neg = bw_negative(clear_rows=30).astype(float)
    neg[:40] = 65535                       # clipped gate
    neg = neg.astype(np.uint16)
    assert film_type(neg)[0] == "bw"
    base, n = film_base(neg, orange=False)
    assert n >= 20 and base.max() < 60000
    raw = tmp_path / "bwclip.tif"
    tifffile.imwrite(str(raw), neg, photometric="rgb")
    assert cli.main(["process", str(raw)]) == 0      # no _ir.tif, dust on by default
    assert (tmp_path / "bwclip_final.tif").exists()


def test_bw_slide_with_bright_band_stays_positive():
    """A neutral slide whose brightest rows are an even, steady band (like sky) passed
    every clear-film test until clear film had to be the outermost film, at a frame end."""
    from test_dust import synthetic_frame
    from coolscan.negative import film_type
    assert film_type(synthetic_frame()[0])[0] == "positive"
