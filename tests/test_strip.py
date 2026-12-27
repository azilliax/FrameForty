"""Strip adapter (SA-21): finding pictures and joining scan windows, against the simulator."""

from dataclasses import replace

import numpy as np
import pytest

from coolscan.cli import read_scan
from coolscan.protocol import Coolscan, ScanSettings
from coolscan.simulator import SimulatedLS40, StripModel
from coolscan.strip import (END_EXTENSION, EXTENSION_TOLERANCE, LAST_WINDOW_LIMIT, WINDOW_OVERLAP, analyse,
                            join, plan, register, runs, survey, uniform_rows)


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
        # one survey row, plus how far the real window steps (-23, -12) differ from the
        # model's WINDOW_OVERLAP; the last window's position isn't known at all (+69 real)
        tol = pitch + 8 if pic.number < m.n_pictures else pitch + 100
        assert abs(pic.start - a) <= tol and abs(pic.end - b) <= tol, (pic, (a, b))
    cs.close()


def test_every_picture_straddles_two_windows():
    """Like the real strip: each picture needs rows from the next window, and every
    join is registered (window 1 / 2 overlap; later windows via the end extension).
    The last picture's short tail in window 5, the window with the strip's end, is
    left out instead: that window can't be registered (real LS-40, 2026-12-11)."""
    sim, cs, m = make()
    lay = survey(cs, base_settings(cs), read_scan)
    assert lay.last_window == 5
    for pic in lay.pictures:
        parts = plan(lay, pic, margin=57, register_rows=345)
        if pic.number == m.n_pictures:
            assert [p.window for p in parts] == [pic.number]
            assert parts[0].ymax == lay.window_height - 1 + LAST_WINDOW_LIMIT
            assert parts[0].cut_end > 0
            continue
        assert [p.window for p in parts] == [pic.number, pic.number + 1]
        assert parts[1].register and parts[0].cut_end == 0
        if pic.number > 1:  # the first part runs past its window's end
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
    info = {}
    H = SimulatedLS40.BOUNDARY_Y
    out = join(pieces, g.pitchy, H, g.pitchx, info=info)
    pos = np.concatenate([m.window_start(part.window, H) + part.ymin + np.arange(a, b) * g.pitchy
                          for (part, img), (a, b) in zip(pieces, info["rows"])])
    W = pieces[0][1].shape[1]
    lo, hi = info["cols"]
    # Film position (fraction across) of every output column, per part: each part's
    # columns come from its own window, which the simulator shifts sideways.
    fxs = []
    for j, ((part, img), (a, b)) in enumerate(zip(pieces, info["rows"])):
        fx = (np.arange(lo, hi) - info["dx"][j] + 0.5) / W + m.x_offset(part.window) / m.width_units
        fxs += [fx] * (b - a)
        # the sideways correction is right to within half a pixel
        true = (m.x_offset(part.window) - m.x_offset(pieces[0][0].window)) / g.pitchx
        # (at 290 dpi the overlap is too few rows to register: the 0.6 px shift is left)
        tol = 0.5 if g.pitchx <= 5 else 1.0
        assert abs(info["dx"][j] - true) <= tol + 1e-9, f"part {j}: dx {info['dx'][j]}, true {true:.2f} px"
    return out, (pos, fxs), g


def check_rows_match_film(out, where, m):
    pos, fxs = where
    expect = np.stack([m.values(p, fx, 1) for p, fx in zip(pos, fxs)])
    got = out[..., 0].astype(np.float64)
    k = (got * expect).sum() / (expect * expect).sum()
    return np.abs(got - k * expect).max(axis=1) / got.max()


@pytest.mark.parametrize("dpi", [580, 290])
def test_joined_pictures_are_continuous_film(dpi):
    """Every row of each joined picture is real film from the expected place, and
    across every seam the rows keep their spacing to within half a row: nothing
    repeated, nothing missing (the simulator's windows overlap or leave film out
    between them like the real LS-40's, see StripModel.window_gaps, so an
    unregistered end-to-end join would fail at 2900 dpi)."""
    sim, cs, m = make()
    s = base_settings(cs)
    lay = survey(cs, s, read_scan)
    for pic in lay.pictures:
        out, where, g = scan_picture(cs, s, lay, pic, dpi, m)
        pos = where[0]
        assert len(pos) == out.shape[0]
        err = check_rows_match_film(out, where, m)
        assert err.max() < 0.01, f"picture {pic.number}: rows {np.flatnonzero(err >= 0.01)[:10]} aren't the film"
        steps = np.diff(pos)
        # No whole row repeated or missing. Windows overlap by amounts that aren't whole
        # rows (real: 23 and 12 units), so a seam can be off by up to a row less one unit.
        tol = g.pitchy - 1
        assert np.abs(steps - g.pitchy).max() <= tol, f"picture {pic.number}: seam steps {sorted(set(steps))}"
        a, b = m.picture_spans()[pic.number - 1]
        if pic.number == m.n_pictures:  # stops at window 4's usable limit (see plan; rows on the scan grid)
            b = min(b, m.window_start(4, SimulatedLS40.BOUNDARY_Y) + SimulatedLS40.BOUNDARY_Y + LAST_WINDOW_LIMIT
                    - g.pitchy)
        assert pos[0] <= a and pos[-1] >= b - g.pitchy  # the whole picture is there
    cs.close()


def test_join_registers_when_survey_estimate_is_off():
    """The survey's window 1 / 2 overlap is only accurate to a survey row; the
    join's own correlation search must find the exact overlap."""
    sim, cs, m = make()
    s = base_settings(cs)
    lay = survey(cs, s, read_scan)
    lay.overlap12 += 20  # pretend the survey was 2 rows (290 dpi) off
    out, where, g = scan_picture(cs, s, lay, lay.pictures[0], 580, m)
    assert check_rows_match_film(out, where, m).max() < 0.01
    assert np.abs(np.diff(where[0]) - g.pitchy).max() <= g.pitchy - 1
    cs.close()


def test_end_extension_stays_inside_what_the_scanner_captures():
    """The extension past a window's end must stay inside the real film the scanner
    captures there (~55-68 units on the real LS-40) or the overlap would be smear.
    (The scan reads only up to the extension; the tolerance is where the next window
    may start, which the real scanner varies by -3..+6 units.)"""
    assert END_EXTENSION < StripModel().slot_extra
    # ... and leave enough overlap to register on wherever the next window starts
    assert END_EXTENSION - EXTENSION_TOLERANCE >= 24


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
    w3 = 3832 + 4332 - WINDOW_OVERLAP
    assert starts == [240, 3832 + 770, w3 + 740, w3 + 4332 - WINDOW_OVERLAP + 680]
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


def test_picture_running_past_the_last_window_with_film():
    """Real LS-40 + SA-21 (2026-12-12, a 4-picture strip that ends right at picture 4):
    window 5 has no film, so picture 4's margin must not plan a scan there (the scanner
    reports no film). The picture stops at window 4's usable limit instead."""
    m = StripModel(last_picture=3860, trail_clear=0)
    sim, cs, _ = make(m)
    lay = survey(cs, base_settings(cs), read_scan)
    assert max(w.index for w in lay.windows) == 4
    pic = lay.pictures[-1]
    parts = plan(lay, pic, margin=57, register_rows=345)
    assert [p.window for p in parts] == [4]
    assert parts[-1].ymax == lay.window_height - 1 + LAST_WINDOW_LIMIT
    assert not parts[-1].open_end  # this picture ends inside window 4
    out, where, g = scan_picture(cs, base_settings(cs), lay, pic, 580, m)
    assert check_rows_match_film(out, where, m).max() < 0.01
    cs.close()


def test_picture_cut_by_the_strip_end_is_flagged():
    """Real (2026-12-12): picture 4 ran on to the strip's end, past window 4; window 5 had
    no film. The survey can't see past window 4, so the plan flags it as open-ended."""
    m = StripModel(last_picture=3940, trail_clear=0)   # film ends between window 4 and window 5
    sim, cs, _ = make(m)
    lay = survey(cs, base_settings(cs), read_scan)
    assert max(w.index for w in lay.windows) == 4
    parts = plan(lay, lay.pictures[-1], margin=57, register_rows=345)
    assert [p.window for p in parts] == [4] and parts[-1].open_end
    cs.close()


def test_metering_ignores_the_margin_over_empty_gate():
    """Real (2026-12-12, flipped strip): picture 1 began 1.4 mm into window 1, so its 0.5 mm
    margin reached the empty gate before the strip and metering exposed for the gate:
    3x too dark. Metering now leaves out empty gate (but keeps the clear film)."""
    from coolscan.metering import meter_exposure
    from coolscan.strip import metering_rows
    m = StripModel(lead_gate=150, lead_clear=10)
    sim, cs, _ = make(m)
    s = base_settings(cs)
    lay = survey(cs, s, read_scan)
    exps = []
    for pic in lay.pictures[:2]:
        parts = plan(lay, pic, margin=57, register_rows=114)
        main = max(parts, key=lambda p: p.ymax - p.ymin)
        m0, m1 = metering_rows(lay, pic, main)
        # no empty gate metered, but the clear film of the margins is (negative base)
        assert lay.window_start(main.window) + m0 >= m.lead_gate
        assert m0 <= main.ymin + 30 or pic.number == 1
        exps.append(meter_exposure(cs, replace(s, frame=main.window, ymin=m0, ymax=m1))[1])
    assert abs(exps[0] / exps[1] - 1) < 0.05
    cs.close()


@pytest.mark.parametrize("overlap", [46, 20])
def test_small_window12_overlap_is_measured_on_grain(overlap):
    """Real (2026-12-12, flipped strip): windows 1 and 2 overlapped by only 0.4 mm, below
    the survey's search range, over flat sky, so they were joined end to end. Full
    resolution finds window 2's first rows in window 1 (real: correlation 0.973)."""
    sim, cs, m = make(StripModel(overlap12=overlap))
    lay = survey(cs, base_settings(cs), read_scan)
    assert lay.overlap12_known
    assert abs(lay.overlap12 - overlap) <= 2
    cs.close()


def test_long_clear_leader():
    """A strip with a long clear leader: window 1 holds no picture and the window 1 / 2
    overlap is clear film, so it can't be measured. No picture spans windows 1 and 2,
    so that doesn't matter; the pictures are still found. The survey used to take the
    clear leader (uniform, like empty gate) for the end of the strip and stop."""
    m = StripModel(lead_clear=4600, n_pictures=3, last_picture=4060)
    sim, cs, _ = make(m)
    lay = survey(cs, base_settings(cs), read_scan)
    assert len(lay.pictures) == 3
    assert all(p.start >= lay.window_height - lay.overlap12 for p in lay.pictures)
    # (a picture reaching window 5 is placed by prediction: slot 5's step is unknown)
    w5 = lay.window_start(5)
    for pic, (a, b) in zip(lay.pictures, m.picture_spans()):
        if pic.end <= w5:
            assert abs((pic.end - pic.start) - (b - a)) <= 40
    assert lay.pictures[0].end <= w5
    cs.close()


def test_picture_starting_in_the_window_overlap_uses_the_later_window():
    """Real (2026-12-12, a strip with a long leader): picture 1 began 0.35 mm before window
    1's end, inside the 2.5 mm window 1 / 2 overlap. Window 2 holds its start, so window 1
    isn't scanned for a sliver to join on."""
    m = StripModel(lead_clear=4250 - 150 - 150, overlap12=290, n_pictures=3, last_picture=4060)
    sim, cs, _ = make(m)
    lay = survey(cs, base_settings(cs), read_scan)
    pic = lay.pictures[0]
    assert lay.window_start(2) < pic.start - 57 < lay.window_height
    parts = plan(lay, pic, margin=57, register_rows=114)
    assert parts[0].window == 2
    cs.close()


def test_window5_located_when_it_overlaps_window4():
    """Real (2026-12-12, 3-picture strip with a long leader): window 5 started ~424 units
    before window 4's end (grain match 0.96 on four blocks), not 18 like slots 3 and 4.
    The survey locates it, and the picture running into it is joined there."""
    m = StripModel(lead_clear=4250 - 150 - 150, overlap12=290, n_pictures=3, last_picture=4060,
                   window_gaps=(-23, -12, -424, 0))
    sim, cs, _ = make(m)
    lay = survey(cs, base_settings(cs), read_scan)
    H = lay.window_height
    assert 5 in lay.starts and abs(lay.starts[5] - m.window_start(5, H)) <= 2 * lay.windows[0].pitch
    pic = lay.pictures[-1]
    parts = plan(lay, pic, margin=57, register_rows=114)
    assert parts[-1].window == 5 and not parts[-1].cut_end
    out, where, g = scan_picture(cs, base_settings(cs), lay, pic, 580, m)
    assert check_rows_match_film(out, where, m).max() < 0.01
    cs.close()


def test_straight_edge_does_not_locate_window5():
    """In the simulator a block of clear film meeting the empty gate matched the end of a
    picture in window 4 (correlation 0.93, at the sideways search limit). Such a block
    is now rejected, and window 5 stays unlocated."""
    m = StripModel(lead_gate=150, lead_clear=10)
    sim, cs, _ = make(m)
    lay = survey(cs, base_settings(cs), read_scan)
    assert 5 in lay.unlocated and 5 not in lay.starts
    cs.close()


def test_bw_strip_gaps_found():
    """Real (2026-12-12, a 6-frame black-and-white negative strip): the clear gaps carry
    dust specks and a falloff across the film, so no row passed the uniformity test and
    the survey reported one 223 mm picture. On monochrome film a gap is a band of clear
    film right across."""
    from coolscan.strip import uniform_rows
    m = StripModel(mono=True)
    sim, cs, _ = make(m)
    lay = survey(cs, base_settings(cs), read_scan)
    assert lay.monochrome
    assert not any(uniform_rows(w.image)[50:].any() for w in lay.windows[1:4])  # the old rule finds nothing
    assert len(lay.pictures) == 4
    for pic, (a, b) in list(zip(lay.pictures, m.picture_spans()))[:3]:
        assert abs(pic.start - a) <= 20 and abs(pic.end - b) <= 20
    cs.close()


def test_colour_strip_is_not_monochrome():
    sim, cs, m = make()
    lay = survey(cs, base_settings(cs), read_scan)
    assert not lay.monochrome and len(lay.pictures) == 4
    cs.close()


def test_flat_block_does_not_register():
    """Found porting to C++ (2026-12-12): a join whose new part held only clear film (flat in
    the simulator) was "registered" on floating-point noise (correlation 0.31-0.54) with a
    6 px sideways shift. A block with no detail can't register: use the prediction."""
    rng = np.random.default_rng(0)
    prev = (20000 * (1 + 0.05 * rng.standard_normal((200, 300, 3)))).astype(np.uint16)
    flat = np.full((5, 300, 3), 59312, np.uint16)
    assert register(prev, flat, 13, 5, 6) == (13, 0, 0.0)


def test_picture_starting_in_overlap_joins_without_shift():
    m = StripModel(lead_clear=4250 - 150 - 150, overlap12=290, n_pictures=3, last_picture=4060)
    sim, cs, _ = make(m)
    s = base_settings(cs)
    lay = survey(cs, s, read_scan)
    out, where, g = scan_picture(cs, s, lay, lay.pictures[0], 580, m)
    assert check_rows_match_film(out, where, m).max() < 0.01
    cs.close()
