"""Dust and scratch removal without infrared (black-and-white film)."""
import numpy as np
import tifffile

from coolscan import cli
from coolscan.marks import detect_marks, label, remove_marks


def test_label_components():
    m = np.zeros((8, 10), bool)
    m[1:3, 1:3] = True          # a block
    m[3, 3] = True              # touches it diagonally: same component
    m[1, 7:9] = True            # separate
    m[5:8, 6] = True            # separate, vertical
    lab, n = label(m)
    assert n == 3
    assert lab[1, 1] == lab[3, 3] != lab[1, 7]
    assert len({lab[5, 6], lab[7, 6]}) == 1 and lab[5, 6] not in (lab[1, 1], lab[1, 7])
    assert (lab > 0).sum() == m.sum()
    assert label(np.zeros((4, 4), bool))[1] == 0


def bw_scene(h=600, w=800, seed=3):
    """A B&W negative (linear transmission) with picture detail that must survive and
    dust and a scratch that must go. Modelled on the real 2026-12-12 strip: grain ~3%,
    dust specks 2-6 px at 10-20 grain sigmas, hairline scratches 1-2 px."""
    rng = np.random.default_rng(seed)
    yy, xx = np.mgrid[0:h, 0:w]
    dens = 0.6 + 0.3 * (xx / w)                                   # smooth gradient (sky, road)
    dens[:, 560:] += 0.5                                          # a step edge (a wall)
    rail = (yy > 380) & (yy < 560) & (xx > 60) & (xx < 360) & ((xx % 14) < 4)
    dens[rail] += 0.45                                            # railing bars: bright in the positive
    frame = (yy >= 420) & (yy < 423) & (xx > 600) & (xx < 780)
    dens[frame] += 0.4                                            # a thin bright picture line next to the wall's ...
    dens[(yy > 405) & (yy < 440) & (xx > 600) & (xx < 780) & ~frame] -= 0.35  # ... dark window pane
    picture = rail | frame
    marks = np.zeros((h, w), bool)
    for _ in range(25):                                           # dust on smooth film
        cy, cx, r = rng.uniform(30, 330), rng.uniform(30, 530), rng.uniform(1.5, 3.5)
        d = (yy - cy) ** 2 + (xx - cx) ** 2 <= r * r
        dens[d] += 0.6
        marks |= d
    scratch = (np.abs(yy - (60 + 0.25 * (xx - 100))) < 1.0) & (xx > 100) & (xx < 500)
    dens[scratch] += 0.25
    grain = rng.standard_normal((h, w))
    grain = (grain + np.roll(grain, 1, 0) + np.roll(grain, 1, 1) + np.roll(grain, (1, 1), (0, 1))) / 2
    neg = 50000 * 10 ** (-dens) * np.exp(0.03 * grain)
    rgb = np.clip(neg[..., None] * np.array([0.8, 1.0, 0.97]), 0, 65535).astype(np.uint16)
    return rgb, marks, scratch, picture


def test_dust_and_scratch_found_picture_kept():
    rgb, marks, scratch, picture = bw_scene()
    res = detect_marks(rgb)
    assert res.mask[marks].mean() > 0.9
    assert res.mask[scratch].mean() > 0.8
    assert res.mask[picture].mean() < 0.02
    edge = np.zeros_like(picture)
    edge[:, 555:566] = True
    assert res.mask[edge].mean() < 0.01
    assert res.mask.mean() < 0.03


def test_fill_removes_marks_only():
    rgb, marks, scratch, picture = bw_scene()
    out, res = remove_marks(rgb)
    d = -np.log(np.maximum(out[..., 1].astype(float), 1))
    d0 = -np.log(np.maximum(rgb[..., 1].astype(float), 1))
    ring = np.zeros_like(marks)
    from coolscan.dust import dilate
    ring = dilate(marks, 6) & ~dilate(marks, 3)
    # filled dust is as dense as the film around it (it was 0.6 denser)
    assert abs(d[marks].mean() - d0[ring].mean()) < 0.05
    assert np.array_equal(out[~res.mask], rgb[~res.mask])
    assert np.array_equal(out[picture], rgb[picture])


def test_clean_film_changes_little():
    rng = np.random.default_rng(5)
    flat = (30000 * np.exp(0.03 * rng.standard_normal((300, 400)))).astype(np.uint16)
    res = detect_marks(flat)
    assert res.mask.mean() < 0.002


def test_cli_process_bw_removes_dust_without_ir(tmp_path):
    from test_negative import bw_negative
    neg = bw_negative().astype(float)
    neg[200:206, 300:306] *= 0.3                  # a dust speck on the picture
    raw = tmp_path / "bw.tif"
    tifffile.imwrite(str(raw), np.clip(neg, 0, 65535).astype(np.uint16), photometric="rgb")
    assert cli.main(["process", str(raw), "--save-mask"]) == 0
    mask = tifffile.imread(str(tmp_path / "bw_final_mask.png")) if False else None
    from PIL import Image
    mask = np.asarray(Image.open(tmp_path / "bw_final_mask.png")) > 0
    assert mask[200:206, 300:306].all()
    out = tifffile.imread(str(tmp_path / "bw_final.tif"))
    assert out.ndim == 2                          # greyscale
    # the speck is filled: like its neighbours, not a white spot
    assert abs(int(out[203, 303]) - int(out[203, 290])) < 3000
    assert "without infrared" in tifffile.TiffFile(str(tmp_path / "bw_final.tif")).pages[0].description
