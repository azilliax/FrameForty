"""Tests for infrared dust removal (coolscan.dust) on synthetic film frames."""

import numpy as np
import pytest

from coolscan import dust


# ------------------------------------------------------------ filter checks

def _brute_max(a, r):
    H, W = a.shape
    out = np.empty_like(a)
    for y in range(H):
        for x in range(W):
            out[y, x] = a[max(0, y - r):y + r + 1, max(0, x - r):x + r + 1].max()
    return out


@pytest.mark.parametrize("r", [1, 2, 5])
def test_max_filter_matches_brute_force(r):
    rng = np.random.default_rng(r)
    a = rng.normal(size=(23, 31)).astype(np.float32)
    assert np.array_equal(dust.max_filter(a, r), _brute_max(a, r))
    assert np.array_equal(dust.min_filter(a, r), -_brute_max(-a, r))


def test_box_mean_matches_brute_force_inside():
    rng = np.random.default_rng(0)
    a = rng.normal(size=(20, 25)).astype(np.float32)
    r = 2
    m = dust.box_mean(a, r)
    for y in range(r, 20 - r):
        for x in range(r, 25 - r):
            assert m[y, x] == pytest.approx(a[y - r:y + r + 1, x - r:x + r + 1].mean(), abs=1e-5)


def test_reconstruct_grows_only_connected_regions():
    allowed = np.zeros((10, 10), bool)
    allowed[1:4, 1:4] = True     # region with a seed
    allowed[6:9, 6:9] = True     # region without a seed
    seeds = np.zeros_like(allowed)
    seeds[2, 2] = True
    out = dust.reconstruct(seeds, allowed)
    assert out[1:4, 1:4].all()
    assert not out[6:9, 6:9].any()


# ------------------------------------------------------------ synthetic frame

def synthetic_frame(seed=1, H=400, W=600):
    """A film frame: smooth picture, IR with ghost + grain + mount, and known dust."""
    rng = np.random.default_rng(seed)
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    # picture: smooth gradients plus a sharp-edged "building" and thin dark picture lines
    pic = 0.3 + 0.4 * (xx / W) + 0.2 * np.sin(yy / 37.0)
    pic[150:300, 200:260] *= 0.4
    pic[:, 400:402] *= 0.5                       # thin dark line in the picture (not dust)
    rgb = np.stack([pic * 0.9, pic, pic * 0.8], -1)

    # IR: bright, with a faint ghost of the picture, grain noise, and a dark mount border
    ir = 50000.0 * (1 - 0.08 * (1 - pic)) * (1 + rng.normal(0, 0.02, (H, W)))
    mount = np.zeros((H, W), bool)
    mount[:25, :] = mount[-25:, :] = True
    mount[:, :30] = mount[:, -30:] = True

    # dust: discs of various sizes and opacities, plus a thin scratch
    truth = np.zeros((H, W), bool)
    specks = []
    for _ in range(40):
        r = rng.uniform(1.0, 6.0)
        cy, cx = rng.uniform(60, H - 60), rng.uniform(70, W - 70)
        t = rng.uniform(0.05, 0.45)              # IR transmission through the speck
        d = (yy - cy) ** 2 + (xx - cx) ** 2 <= r * r
        truth |= d
        specks.append(d)
        ir[d] *= t
        rgb[d] *= t
    scratch = (np.abs(xx - 0.5 * yy - 100) < 1.0) & (yy > 80) & (yy < 200)
    truth |= scratch
    ir[scratch] *= 0.3
    rgb[scratch] *= 0.3

    clean_rgb = np.stack([pic * 0.9, pic, pic * 0.8], -1)
    ir[mount] = 900.0
    rgb[mount] = 0.01
    clean_rgb[mount] = 0.01
    to16 = lambda a: np.clip(a * 60000, 0, 65535).astype(np.uint16)
    return to16(rgb), np.clip(ir, 0, 65535).astype(np.uint16), truth, mount, to16(clean_rgb)


def test_detects_dust_and_scratch():
    rgb, ir, truth, mount, _ = synthetic_frame()
    res = dust.detect_dust(ir)
    found = res.mask[truth].mean()
    assert found > 0.97, f"only {found:.1%} of dust pixels detected"


def test_no_false_positives_on_picture_ghost_grain_or_mount():
    rgb, ir, truth, mount, _ = synthetic_frame()
    res = dust.detect_dust(ir)
    near_dust = dust.dilate(truth, dust.DustParams().grow_px + 2)
    false = res.mask & ~near_dust
    assert false.sum() < 0.001 * truth.size, f"{false.sum()} false-positive pixels"
    assert not res.mask[mount].any()
    # the thin dark picture line and the dark "building" are picture content, not dust
    # (where a speck happens to lie across them, it is of course still removed)
    assert not false[:, 400:402].any()
    assert not false[160:290, 210:250].any()


def test_clean_frame_has_no_detections():
    rng = np.random.default_rng(5)
    ir = (50000 * (1 + rng.normal(0, 0.02, (300, 300)))).astype(np.uint16)
    res = dust.detect_dust(ir)
    assert res.mask.sum() == 0


def test_remove_dust_restores_picture():
    rgb, ir, truth, mount, clean = synthetic_frame()
    cleaned, res = dust.remove_dust(rgb, ir)
    assert cleaned.dtype == rgb.dtype and cleaned.shape == rgb.shape
    err_before = np.abs(rgb[truth].astype(float) - clean[truth]).mean()
    err_after = np.abs(cleaned[truth].astype(float) - clean[truth]).mean()
    assert err_after < 0.1 * err_before
    # untouched outside the mask
    assert np.array_equal(cleaned[~res.mask], rgb[~res.mask])


def test_sensitivity_scales_thresholds():
    lo, hi = dust.DustParams.for_sensitivity(0.5), dust.DustParams.for_sensitivity(2.0)
    base = dust.DustParams()
    assert lo.seed_min == pytest.approx(base.seed_min * 2)
    assert hi.grow_sigma == pytest.approx(base.grow_sigma / 2)
    with pytest.raises(ValueError):
        dust.DustParams.for_sensitivity(0)


def test_size_mismatch_is_rejected():
    with pytest.raises(ValueError):
        dust.remove_dust(np.zeros((10, 10, 3), np.uint16), np.zeros((10, 11), np.uint16))


# ------------------------------------------------------------ CLI

def test_cli_process_dust_only_and_simulated_scan(tmp_path):
    import tifffile
    from coolscan.cli import main

    rgb, ir, truth, mount, _ = synthetic_frame()
    src = tmp_path / "frame.tif"
    tifffile.imwrite(src, rgb, photometric="rgb", resolution=(2900, 2900), resolutionunit="INCH")
    tifffile.imwrite(tmp_path / "frame_ir.tif", ir)
    assert main(["process", str(src), "--no-color", "--save-mask"]) == 0
    out = tifffile.imread(tmp_path / "frame_final.tif")
    assert out.shape == rgb.shape
    assert (tmp_path / "frame_final_mask.png").exists()
    # dust only: still linear, untouched outside the dust
    assert np.array_equal(out[~dust.dilate(truth, 4)], rgb[~dust.dilate(truth, 4)])

    # dust removal without an IR file is a clear error, not a crash
    tifffile.imwrite(tmp_path / "lonely.tif", rgb, photometric="rgb")
    assert main(["process", str(tmp_path / "lonely.tif")]) == 2
    # ... but colour correction alone works without IR
    assert main(["process", str(tmp_path / "lonely.tif"), "--no-dust"]) == 0
    assert (tmp_path / "lonely_final.tif").exists()

    # scan --dust implies --infrared and writes the processed copy
    assert main(["scan", "--simulate", "--dust", "--dpi", "725", "-o", str(tmp_path / "s.tif")]) == 0
    assert (tmp_path / "s_ir.tif").exists() and (tmp_path / "s_final.tif").exists()
