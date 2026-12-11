"""Strip adapter (SA-21): finding pictures and joining scan windows, against the simulator."""

from dataclasses import replace

import numpy as np
import pytest

from coolscan.cli import read_scan
from coolscan.protocol import Coolscan, ScanSettings
from coolscan.simulator import SimulatedLS40, StripModel
from coolscan.strip import (END_EXTENSION, EXTENSION_TOLERANCE, analyse, join, plan, runs, survey,
                            uniform_rows)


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
    """Like the real strip: each picture needs rows from the next window, and every
    join is registered (window 1 / 2 overlap; later windows via the end extension)."""
    sim, cs, m = make()
    lay = survey(cs, base_settings(cs), read_scan)
    for pic in lay.pictures:
        parts = plan(lay, pic, margin=57, register_rows=345)
        assert [p.window for p in parts] == [pic.number, pic.number + 1]
        assert parts[1].register
        if pic.number > 1:  # end-to-end windows: the first part runs past its window's end
            assert parts[0].ymax == lay.window_height - 1 + END_EXTENSION
    cs.close()


def scan_picture(cs, s, lay, pic, dpi, m):
    """Scan and join one picture; also return the true strip position of every output row."""
    parts = plan(lay, pic, margin=57, register_rows=345, pitch=2900 // dpi)
    pieces = []
    for part in parts:
        q = replace(s, frame=part.window, ymin=part.ymin, ymax=part.ymax, resolution=dpi,
                    exposure=1.0, exposure_rgb=(1000.0, 1000.0, 1000.0))
        img, g = read_scan(cs, q)
        pieces.append((part, img))
    kept = []
    out = join(pieces, g.pitchy, kept)
    H = SimulatedLS40.BOUNDARY_Y
    pos = np.concatenate([m.window_start(part.window, H) + part.ymin + np.arange(o, img.shape[0]) * g.pitchy
                          for (part, img), o in zip(pieces, kept)])
    return out, pos, g


def check_rows_match_film(out, pos, m):
    x = (np.arange(out.shape[1]) + 0.5) / out.shape[1]
    expect = np.stack([m.values(p, x, 1) for p in pos])
    got = out[..., 0].astype(np.float64)
    k = (got * expect).sum() / (expect * expect).sum()
    return np.abs(got - k * expect).max(axis=1) / got.max()


@pytest.mark.parametrize("dpi", [580, 290])
def test_joined_pictures_are_continuous_film(dpi):
    """Every row of each joined picture is real film from the expected place, and
    across every seam the rows keep their spacing to within half a row: nothing
    repeated, nothing missing (the simulator skips 4 units between windows, as the
    real LS-40 does, so an unregistered end-to-end join would fail at 2900 dpi)."""
    sim, cs, m = make()
    s = base_settings(cs)
    lay = survey(cs, s, read_scan)
    for pic in lay.pictures:
        out, pos, g = scan_picture(cs, s, lay, pic, dpi, m)
        assert len(pos) == out.shape[0]
        err = check_rows_match_film(out, pos, m)
        assert err.max() < 0.01, f"picture {pic.number}: rows {np.flatnonzero(err >= 0.01)[:10]} aren't the film"
        steps = np.diff(pos)
        assert np.abs(steps - g.pitchy).max() <= g.pitchy / 2, f"picture {pic.number}: seam steps {sorted(set(steps))}"
        a, b = m.picture_spans()[pic.number - 1]
        assert pos[0] <= a and pos[-1] >= b - g.pitchy  # the whole picture is there
    cs.close()


def test_join_registers_when_survey_estimate_is_off():
    """The survey's window 1 / 2 overlap is only accurate to a survey row; the
    join's own correlation search must find the exact overlap."""
    sim, cs, m = make()
    s = base_settings(cs)
    lay = survey(cs, s, read_scan)
    lay.overlap12 += 20  # pretend the survey was 2 rows (290 dpi) off
    out, pos, g = scan_picture(cs, s, lay, lay.pictures[0], 580, m)
    assert check_rows_match_film(out, pos, m).max() < 0.01
    assert np.abs(np.diff(pos) - g.pitchy).max() <= g.pitchy / 2
    cs.close()


def test_end_extension_stays_inside_what_the_scanner_captures():
    """The extension past a window's end must stay inside the real film the scanner
    captures there (~55-68 units on the real LS-40) or the overlap would be smear."""
    assert END_EXTENSION + EXTENSION_TOLERANCE < StripModel().slot_extra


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


def test_low_contrast_picture_is_not_a_gap():
    """Regression (real survey, 2026-12-10): picture 4, a flat beach at the survey's
    low exposure, had row std ~5.5-6 and was taken for a gap with a threshold of 6.
    Real gaps / clear base are 0.9-2.1."""
    rng = np.random.default_rng(1)

    def window(gaps, gate=None, contrast=30.0):
        img = np.clip(57 + rng.normal(0, contrast, size=(433, 287, 1)), 0, 255).repeat(3, axis=2)
        for a, b in gaps:
            img[a:b] = np.clip(104 + rng.normal(0, 1.0, size=(b - a, 287, 1)), 0, 255)
        if gate:
            img[gate[0]:gate[1]] = 229
        return img.astype(np.uint8)

    w2 = window([(57, 77)])
    w1 = window([(16, 24)], gate=(0, 15))
    w1[-50:] = w2[:50]
    w4 = window([(54, 68)], contrast=5.6)  # low-contrast picture 4
    w5 = window([(36, 47)], gate=(47, 433), contrast=5.6)
    lay = analyse([w1, w2, window([(59, 74)]), w4, w5], 4332, 10, 25.4 / 2900)
    assert len(lay.pictures) == 4
    assert abs(lay.pictures[3].length_mm(25.4 / 2900) - 35.1) < 0.3
