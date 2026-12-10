"""Tests for colour correction / fade restoration (coolscan.color) and balanced metering."""

import numpy as np
import pytest

from coolscan import color


def srgb_decode(v):
    v = np.asarray(v, np.float64)
    return np.where(v <= 0.04045, v / 12.92, ((v + 0.055) / 1.055) ** 2.4)


def scene(H=300, W=450):
    """A linear scene in [0,1]: grey ramp, neutral patches and some coloured patches, inside a black mount."""
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float64)
    lum = np.clip(0.005 + 0.95 * (xx - 25) / (W - 50), 0.005, 0.955)  # grey ramp, near black to near white
    img = np.stack([lum, lum, lum], -1)
    img[40:90, 60:140] = [0.6, 0.15, 0.1]      # red
    img[40:90, 180:260] = [0.1, 0.45, 0.12]    # green
    img[40:90, 300:380] = [0.08, 0.12, 0.5]    # blue
    neutral = {(200, 100): 0.08, (200, 225): 0.2, (200, 350): 0.6}
    for (cy, cx), v in neutral.items():
        img[cy - 20:cy + 20, cx - 30:cx + 30] = v
    mount = np.zeros((H, W), bool)
    mount[:20] = mount[-20:] = True
    mount[:, :25] = mount[:, -25:] = True
    return img, mount, neutral


def fade(img, mount):
    """Simulate uneven dye fading: per-channel black lift, white loss and midtone shift."""
    black = np.array([0.03, 0.05, 0.08])
    white = np.array([0.62, 0.92, 0.70])
    gamma = np.array([1.15, 0.9, 1.05])
    f = black + (white - black) * img ** gamma
    f[mount] = 0.002
    return np.clip(f * 65535, 0, 65535).astype(np.uint16)


def test_restores_neutral_greys_and_contrast():
    img, mount, neutral = scene()
    faded = fade(img, mount)
    out, res = color.correct_color(faded)
    assert out.dtype == np.uint16 and out.shape == faded.shape
    lin = srgb_decode(out / 65535.0)
    for (cy, cx), v in neutral.items():
        patch = lin[cy - 10:cy + 10, cx - 20:cx + 20].reshape(-1, 3).mean(0)
        # neutral: channels within 10% of each other (they were up to ~40% apart after fading)
        assert patch.max() / patch.min() < 1.10, (v, patch)
    # contrast restored: darkest and brightest picture content reach near black / white
    pic = lin[30:-30, 35:-35]
    assert np.percentile(pic, 0.5) < 0.02 and np.percentile(pic, 99.5) > 0.9


def test_faded_input_is_strongly_cast_before_correction():
    # guards the test above: the fake fading really produces a cast
    img, mount, neutral = scene()
    faded = fade(img, mount).astype(float)
    p = faded[190:210, 205:245].reshape(-1, 3).mean(0)
    assert p.max() / p.min() > 1.3


def test_coloured_patches_keep_their_hue():
    img, mount, _ = scene()
    out, _ = color.correct_color(fade(img, mount))
    lin = srgb_decode(out / 65535.0)
    for (y0, x0), ch in (((40, 60), 0), ((40, 180), 1), ((40, 300), 2)):
        patch = lin[y0 + 10:y0 + 40, x0 + 10:x0 + 70].reshape(-1, 3).mean(0)
        assert patch.argmax() == ch


def test_strength_zero_is_levels_only():
    img, mount, _ = scene()
    _, res = color.correct_color(fade(img, mount), params=color.ColorParams(strength=0))
    assert res.gamma == [1.0, 1.0, 1.0]


def test_already_neutral_scan_barely_changes_balance():
    img, mount, _ = scene()
    lin = img.copy()
    lin[mount] = 0.002
    _, res = color.correct_color(np.clip(lin * 65535, 0, 65535).astype(np.uint16))
    assert all(abs(g - 1.0) < 0.05 for g in res.gamma)


def test_saturation():
    img, mount, _ = scene()
    faded = fade(img, mount)
    a, _ = color.correct_color(faded)
    b, _ = color.correct_color(faded, params=color.ColorParams(saturation=1.4))
    red_a = a[60:70, 80:120].reshape(-1, 3).astype(float).mean(0)
    red_b = b[60:70, 80:120].reshape(-1, 3).astype(float).mean(0)
    assert (red_b[0] - red_b[1:].mean()) > (red_a[0] - red_a[1:].mean())


def test_srgb_encode_endpoints_and_monotonic():
    v = np.linspace(0, 1, 101)
    e = color.srgb_encode(v)
    assert e[0] == 0 and e[-1] == pytest.approx(1.0)
    assert np.all(np.diff(e) > 0)
    assert np.allclose(srgb_decode(e), v, atol=1e-6)


def test_icc_profile_is_embedded(tmp_path):
    import tifffile
    from coolscan.cli import main

    img, mount, _ = scene()
    src = tmp_path / "slide.tif"
    tifffile.imwrite(src, fade(img, mount), photometric="rgb")
    assert main(["process", str(src), "--no-dust", "--proof"]) == 0
    with tifffile.TiffFile(tmp_path / "slide_final.tif") as tf:
        page = tf.pages[0]
        assert page.dtype == np.uint16
        if color.srgb_icc_profile():
            assert 34675 in page.tags  # InterColorProfile
        assert "colour correction" in page.description
    assert (tmp_path / "slide_final_proof.png").exists()


# ------------------------------------------------------------ balanced metering (simulator)

def _meter(balance, gain):
    from coolscan.metering import meter_exposure
    from coolscan.protocol import Coolscan, ScanSettings
    from coolscan.simulator import SimulatedLS40

    sim = SimulatedLS40(channel_gain=gain)
    cs = Coolscan(sim, poll_s=0.0)
    cs.open()
    try:
        return meter_exposure(cs, ScanSettings(), balance=balance)
    finally:
        cs.close()


def test_linked_metering_keeps_ratios():
    r, g, b = _meter(False, (1.0, 1.0, 0.5))
    assert r / g == pytest.approx(1.0) and b / g == pytest.approx(1000 / 1200)


def test_balanced_metering_gives_weak_channel_more_exposure():
    r, g, b = _meter(True, (1.0, 1.0, 0.5))
    # blue transmits half as much, so it gets about twice the (default-relative) exposure
    assert (b / 1000) / (g / 1200) == pytest.approx(2.0, rel=0.1)
    assert r / g == pytest.approx(1.0, rel=0.05)


def test_scan_color_refuses_negatives(capsys):
    from coolscan.cli import main

    assert main(["scan", "--simulate", "--color", "--negative", "-o", "x.tif"]) == 2
