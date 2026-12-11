"""Strip adapter (SA-21): finding pictures and joining scan windows, against the simulator."""

from dataclasses import replace

import numpy as np
import pytest

from coolscan.cli import read_scan
from coolscan.protocol import Coolscan, ScanSettings
from coolscan.simulator import SimulatedLS40, StripModel
from coolscan.strip import Layout, Picture, analyse, join, plan, runs, survey, uniform_rows


def make(model=None):
    model = model or StripModel()
    sim = SimulatedLS40(n_frames=6, strip=model)
    cs = Coolscan(sim, poll_s=0.0)
    cs.open()
    return sim, cs, model


def base_settings(cs):
    return ScanSettings(depth=cs.info.maxbits, negative=True)


def test_survey_finds_pictures_and_window1_overlap():
    sim, cs, m = make()
    lay = survey(cs, base_settings(cs), read_scan)
    pitch = lay.windows[0].pitch
    assert len(lay.windows) == 5                  # window 5 ends in empty gate: survey stops there
    assert abs(lay.overlap12 - m.overlap12) <= pitch
    assert len(lay.pictures) == m.n_pictures
    for pic, (a, b) in zip(lay.pictures, m.picture_spans()):
        assert abs(pic.start - a) <= pitch and abs(pic.end - b) <= pitch
    cs.close()


def test_every_picture_straddles_two_windows():
    """Like the real strip: each picture needs rows from the next window."""
    sim, cs, m = make()
    lay = survey(cs, base_settings(cs), read_scan)
    for pic in lay.pictures:
        parts = plan(lay, pic, margin=57, register_rows=345)
        assert [p.window for p in parts] == [pic.number, pic.number + 1]
        assert parts[1].register == (pic.number == 1)  # only window 1 / 2 overlap physically
    cs.close()


@pytest.mark.parametrize("dpi", [580, 290])
def test_joined_pictures_are_continuous_film(dpi):
    """Every row of each joined picture is the film at the right position: no seam
    shift, no repeated or missing rows (compared with the simulator's strip)."""
    sim, cs, m = make()
    s = base_settings(cs)
    lay = survey(cs, s, read_scan)
    for pic in lay.pictures:
        parts = plan(lay, pic, margin=57, register_rows=345, pitch=2900 // dpi)
        pieces = []
        for part in parts:
            q = replace(s, frame=part.window, ymin=part.ymin, ymax=part.ymax, resolution=dpi,
                        exposure=1.0, exposure_rgb=(1000.0, 1000.0, 1000.0))
            img, g = read_scan(cs, q)
            pieces.append((part, img))
        out = join(pieces, g.pitchy, search_rows=25)
        W = out.shape[1]
        x = (np.arange(W) + 0.5) / W
        pos = parts[0].start + np.arange(out.shape[0]) * g.pitchy
        expect = np.stack([m.values(p, x, 1) for p in pos])
        got = out[..., 0].astype(np.float64)
        k = (got * expect).sum() / (expect * expect).sum()
        err = np.abs(got - k * expect).max(axis=1) / got.max()
        if pic.number == 1:
            # The registered window 1 / 2 join can only be placed to a whole row, so the
            # rows after it may sit up to half a row off (0-5 units at 290 dpi, none at
            # 2900): allow that on the smooth film, and ignore the picture's sharp end edge.
            a, b = m.picture_spans()[0]
            err[np.abs(pos - b) < g.pitchy] = 0
            after = pos >= parts[0].start + pieces[0][1].shape[0] * g.pitchy
            assert err[after].max() < 0.03
            err[after] = 0
        assert err.max() < 0.01, f"picture {pic.number}: rows {np.flatnonzero(err >= 0.01)[:10]} don't match the film"
        # covers the whole picture plus the margin
        assert pos[0] <= pic.start - 57 + g.pitchy and pos[-1] >= pic.end + 57 - 2 * g.pitchy
    cs.close()


def test_join_registers_when_survey_estimate_is_off():
    """The survey's window 1 / 2 overlap is only accurate to a survey row; the
    join's own correlation search must find the exact overlap."""
    sim, cs, m = make()
    s = base_settings(cs)
    lay = survey(cs, s, read_scan)
    lay.overlap12 += 20  # pretend the survey was 2 rows (290 dpi) off
    pic = lay.pictures[0]
    parts = plan(lay, pic, margin=57, register_rows=345)
    pieces = []
    for part in parts:
        q = replace(s, frame=part.window, ymin=part.ymin, ymax=part.ymax, resolution=580,
                    exposure=1.0, exposure_rgb=(1000.0, 1000.0, 1000.0))
        img, g = read_scan(cs, q)
        pieces.append((part, img))
    out = join(pieces, g.pitchy, search_rows=25)
    x = (np.arange(out.shape[1]) + 0.5) / out.shape[1]
    pos = parts[0].start + np.arange(out.shape[0]) * g.pitchy
    expect = np.stack([m.values(p, x, 1) for p in pos])
    got = out[..., 0].astype(np.float64)
    k = (got * expect).sum() / (expect * expect).sum()
    err = np.abs(got - k * expect).max(axis=1) / got.max()
    err[np.abs(pos - m.picture_spans()[0][1]) < g.pitchy] = 0  # sub-row offset at the sharp edge
    assert err.max() < 0.01
    cs.close()


def test_window_past_slot_end_repeats_last_line():
    """Real LS-40: a window shifted past its slot repeats the slot's last line."""
    sim, cs, m = make()
    s = replace(base_settings(cs), frame=2, preview=True, preview_resolution=290, subframe_mm=5.0,
                exposure=1.0, exposure_rgb=(1000.0, 1000.0, 1000.0))
    img, g = read_scan(cs, s)
    tail = img[-20:, :, 0]
    assert (tail == tail[0]).all()
    cs.close()


def test_analyse_real_layout_numbers():
    """Synthetic survey rows laid out like the real 2026-12-10 previews (290 dpi rows)."""
    rng = np.random.default_rng(0)

    def window(gaps, gate=None):
        img = rng.integers(40, 200, size=(433, 287, 3)).astype(np.uint8)  # picture texture
        for a, b in gaps:
            img[a:b] = 150
        if gate:
            img[gate[0]:gate[1]] = 230
        return img

    w2 = window([(57, 77)])
    w1 = window([(16, 24)], gate=(0, 15))
    w1[-50:] = w2[:50]  # window 1 overlaps window 2 by 50 rows
    ims = [w1, w2, window([(59, 74)]), window([(54, 68)]), window([(36, 47)], gate=(47, 433))]
    lay = analyse(ims, 4332, 10, 25.4 / 2900)
    assert lay.overlap12 == 500
    assert len(lay.pictures) == 4
    starts = [p.start for p in lay.pictures]
    assert starts == [240, 3832 + 770, 8164 + 740, 12496 + 680]
    for pic in lay.pictures:
        assert len(plan(lay, pic, 57, 114)) == 2


def test_runs_and_uniform_rows():
    assert runs(np.array([0, 1, 1, 0, 1])) == [(1, 3), (4, 5)]
    img = np.zeros((4, 50, 3), np.uint8)
    img[1] = np.arange(50)[:, None] * 5
    assert uniform_rows(img).tolist() == [True, False, True, True]


def test_cli_strip_simulated(tmp_path, capsys):
    from coolscan.cli import main
    out = tmp_path / "strip.tif"
    rc = main(["strip", "--simulate", "--sim-strip", "--dpi", "580", "--negative", "--pictures", "2",
               "-o", str(out)])
    assert rc == 0
    text = capsys.readouterr().out
    assert "4 picture(s)" in text
    assert (tmp_path / "strip_survey.png").exists()
    assert (tmp_path / "strip_2.tif").exists() and not (tmp_path / "strip_1.tif").exists()
