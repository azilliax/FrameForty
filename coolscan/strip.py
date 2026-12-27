"""Whole pictures from a film strip (SA-21) by joining scan windows.

The LS-40 + SA-21 scans a strip in fixed windows ("frames") that don't line up
with the pictures (real hardware, 2026-12-09/10, 4-frame negative strip):

* windows 2, 3, ... follow each other with ~4 units (0.035 mm) of film
  skipped between them, and every picture starts ~6.5 mm into its window, so
  ~5 mm of it lands at the top of the next window;
* window 1 is placed from the strip's leading edge and overlaps window 2 by
  ~4.4 mm (50 rows at 290 dpi);
* the scanner only captures inside a window's own slot (past its end it repeats
  the last line), so a shifted window can't reach the rest of the picture;
* the scanner's own negative mode is not consistent between windows: with
  identical SET WINDOW data (negative bit set) it inverted window 1 but not
  windows 2-5 (2026-12-10). So strip scans are always uninverted (raw film).

* but a window does capture ~55-68 units past its nominal end before smearing;
* those extra rows darken progressively (2900 dpi, 2026-12-11: 4% at +8 units,
  13% at +32, 31% at +48 in one window), while inside their nominal areas
  neighbouring windows agree within 1%;
* the step from one window to the next varies (-3 and +6 units on 2026-12-11)
  and the strip moves sideways between windows (-6, -1, -7 px at 2900 dpi).

So a picture is scanned as one part per window it touches, all with the same
exposure and focus. A part that runs to its window's end is extended by
END_EXTENSION units, so every pair of parts overlaps, and the parts are
registered on that overlap in both directions. The output takes each window's
rows only up to its nominal end where the next window covers the film; the
darkened extra rows are used for registration only (and, where film is skipped
between windows, to fill that gap after matching their brightness).

Most of these measurements were made with SANE's window spacing
(resy_max * 1.5 + 1 = 4351 units). The windows are now spaced at the firmware's own
slot size (boundaryy, 4332 units: see Coolscan.read_adapter); at that spacing windows
3 and 4 overlapped the previous one by 23 and 12 units (2026-12-11, WINDOW_OVERLAP),
and window 5 is located by measurement (LOCATE_WINDOWS).

Positions are in scanner units (1/2900 inch on the LS-40) along the strip, with
0 at the start of window 1.
"""

from __future__ import annotations

import logging
from dataclasses import dataclass, field, replace

import numpy as np

from .imaging import gamma_8bit
from .protocol import Coolscan, NoFilmError, ScanSettings

log = logging.getLogger("coolscan.strip")

# Detection parameters (8-bit gamma-encoded survey rows, like a preview PNG).
# A row is "uniform" (gap, clear base, empty gate) below this std. Real LS-40 survey
# (2026-12-10): clear base / gaps 0.9-2.1, empty gate 0.2, the flattest picture rows
# 5.5 (clear base has no grain or dye; any exposed picture area has). 6 was too high:
# a flat beach picture at the survey's low exposure was taken for a gap.
UNIFORM_STD = 3.0
# Empty gate is uniform like clear film, but much brighter: real surveys (2026-12-12)
# gate (212, 241, 230), clear colour-negative base (136, 99, 75). A uniform row counts as
# gate at this fraction of the gate level seen at the start of window 1 or more, so a
# long clear leader isn't taken for the end of the strip.
GATE_LEVEL = 0.9
# Black-and-white negatives (real 2026-12-12): the clear gaps between frames carry dust and
# base texture (row spread 5-8, more than the flattest colour picture rows, 5.5), so
# UNIFORM_STD misses them. On monochrome film a gap is instead a band that is clear right
# across: its 10th-percentile brightness at least CLEAR_FRAC of the clearest film (not
# gate) and at least CLEAR_FLAT of its own 90th percentile. Real B&W: gaps p10 145-165,
# first frame's brightest rows 133. Only on monochrome film: on colour slides a band of
# bright sky could pass. Monochrome: the median chroma of film pixels relative to the
# lamp (gate colour) is below MONO_CHROMA (real B&W 0.03-0.045, colour negatives
# 0.45-0.74).
CLEAR_FRAC = 0.8
CLEAR_FLAT = 0.8
MONO_CHROMA = 0.12
MIN_GAP_MM = 0.5         # shorter uniform runs inside a picture are ignored
MIN_PICTURE_MM = 20.0    # shorter non-uniform runs are edges/noise, not pictures
LONG_PICTURE_MM = 45.0   # longer than this: probably two pictures with no visible gap
MIN_OVERLAP_MM = 1.0     # window 1 / window 2 overlap search range
OVERLAP_MIN_SCORE = 0.95
# When the survey can't find the window 1 / 2 overlap (real 2026-12-12: only 0.4 mm on one
# insertion, below the survey's range, over flat sky), it is measured on film grain at full
# resolution: window 2's first rows are looked for in the end of window 1 (real: 0.973).
# Real overlaps so far 0.4-4.6 mm.
OVERLAP12_MAX = 685       # units (6 mm): how far into window 1 to look
FINE_BLOCK = 40           # rows (units) of window 2 to look for
FINE_COLUMNS = 1200       # central columns used (speed)
FINE_MIN_SCORE = 0.5
# Slot 5 isn't placed like slots 3 and 4 (which overlap the previous window by 5-24 units):
# real 2026-12-12, window 5 started ~424 units before window 4's end on one strip (grain
# match 0.96) but after window 4's end on another. So window 5 is located by measurement.
LOCATE_WINDOWS = (5,)
# A window keeps capturing real film ~55-68 units past its nominal end before it
# smears (real LS-40, 2026-12-09/10), and ~4 units are skipped between windows
# 2, 3, ... So a part that runs to its window's end is extended by this much, and
# the join with the next window is registered on the overlap instead of guessed.
END_EXTENSION = 48
EXTENSION_TOLERANCE = 16  # units: uncertainty of the join after an extended part
SIDEWAYS_TOLERANCE = 24   # units: how far the strip may move sideways between windows
# Windows 3, 4, ... overlap the previous one by about this much with the firmware's slot
# spacing (real LS-40, 4332 spacing, 2026-12-11: 23 and 12 units).
WINDOW_OVERLAP = 18
# A window still captures real film to ~+81 past its end (real 2026-12-11). When the next
# window can't be located (see LOCATE_WINDOWS), a picture running into it stops
# LAST_WINDOW_LIMIT units past the previous window's end instead, with a warning.
LAST_WINDOW_LIMIT = 72
# Light lost per unit past a window's nominal end, for rows no other window covers (the
# end of a picture stopped at LAST_WINDOW_LIMIT). Real, 4332 spacing, 2026-12-11: windows
# 1-3 lost ~2-3% at +32 and 3-5% at +63 (0.0005-0.0008 per unit).
END_FALLOFF = 0.0006
FLAT_DETAIL = 1e-6        # RMS band-passed log detail below this: nothing to register on
JOIN_MIN_SCORE = 0.3      # band-passed correlation: real joins 0.90-0.97 at 2900 dpi, no match < 0.1;
                          # lower resolutions score less (sideways shifts of a fraction of a pixel)


@dataclass
class SurveyWindow:
    """One window's low-resolution survey scan and where it lies on the strip."""
    index: int           # window ("frame") number, 1-based
    start: int           # position of its first row along the strip (units)
    pitch: int           # units per survey row
    image: np.ndarray    # 8-bit gamma-encoded RGB survey image

    @property
    def end(self) -> int:
        """Position just past its last row (units)."""
        return self.start + self.image.shape[0] * self.pitch


@dataclass
class Picture:
    """A picture found on the strip."""
    number: int
    start: int  # units along the strip
    end: int    # exclusive

    def length_mm(self, unit_mm: float) -> float:
        """Length along the strip in mm (`unit_mm`: size of a scanner unit)."""
        return (self.end - self.start) * unit_mm


@dataclass
class Part:
    """One scan of a picture: a range of rows from one window (see plan())."""
    window: int
    ymin: int        # units, relative to the window's own start
    ymax: int        # inclusive
    start: int       # units along the strip (= window start + ymin)
    register: bool   # overlaps the previous part physically: join by correlation
    tolerance: int = 0  # units: how far off the predicted overlap may be
    cut_end: int = 0    # units of the planned range left out at the end (last-window tail)
    open_end: bool = False  # the picture may go on past the last window with film


@dataclass
class Layout:
    """The strip as the survey found it: windows, where they lie, and the pictures."""
    windows: list[SurveyWindow]
    window_height: int  # units
    overlap12: int      # units window 1 overlaps window 2 (0 = none found)
    pictures: list[Picture] = field(default_factory=list)
    overlap12_known: bool = True  # False: not measurable, window 2 assumed to follow window 1
    starts: dict = field(default_factory=dict)    # measured starts (units) of windows 3, ...
    unlocated: set = field(default_factory=set)   # windows whose position couldn't be measured
    gate_level: float = 0.0                       # survey brightness of the empty gate
    monochrome: bool = False                      # black-and-white film
    last_window: int | None = None  # window where the survey found the strip's end

    def window(self, k: int) -> SurveyWindow:
        """The survey of window k."""
        return next(w for w in self.windows if w.index == k)

    def window_start(self, k: int) -> int:
        """Start of window k along the strip, also for windows not surveyed."""
        if k in self.starts:
            return self.starts[k]
        if k == 1:
            return 0
        if k == 2:
            return self.window_height - self.overlap12
        return self.window_start(k - 1) + self.window_height - WINDOW_OVERLAP


# ---------------------------------------------------------------------- analysis
def uniform_rows(img8: np.ndarray, std: float = UNIFORM_STD) -> np.ndarray:
    """Rows that are uniform across the film (gap between pictures, clear base, empty gate).

    Only the middle 80% of the width is used, so film edges and the adapter don't count.
    """
    w = img8.shape[1]
    c = img8[:, w // 10: w - w // 10].astype(np.float64)
    gray = c.mean(axis=2) if c.ndim == 3 else c
    return gray.std(axis=1) < std


def gate_level(img8: np.ndarray) -> float:
    """Brightness (mean 8-bit level) of the empty gate, from window 1's uniform rows."""
    c = img8[:, img8.shape[1] // 10:img8.shape[1] - img8.shape[1] // 10].astype(np.float64)
    m = c.mean(axis=(1, 2))
    u = uniform_rows(img8)
    return float(m[u].max()) if u.any() else 0.9 * 255


def _row_pct(img8: np.ndarray, q) -> np.ndarray:
    """Per row, the q-th percentile of grey level over the middle 80% of the width."""
    w = img8.shape[1]
    g = img8[:, w // 10:w - w // 10].astype(np.float64)
    g = g.mean(axis=2) if g.ndim == 3 else g
    return np.percentile(g, q, axis=1)


def clear_level(images: list[np.ndarray], gate: float) -> float:
    """Brightness (row 10th percentile, 8-bit) of the clearest film that isn't gate."""
    p = np.concatenate([_row_pct(im, 10) for im in images])
    p = p[p < GATE_LEVEL * gate]
    return float(np.percentile(p, 99.5)) if len(p) else 0.0


def clear_rows(img8: np.ndarray, level: float, gate: float) -> np.ndarray:
    """Rows of clear film right across (B&W gaps and leader): bright, flat, not gate."""
    p10, p90 = _row_pct(img8, 10), _row_pct(img8, 90)
    return (p10 >= CLEAR_FRAC * level) & (p10 >= CLEAR_FLAT * p90) & (p10 < GATE_LEVEL * gate)


def monochrome(images: list[np.ndarray], gate_rgb: np.ndarray) -> tuple[bool, float]:
    """Whether the film is black and white: (decision, median chroma against the lamp)."""
    gl = (np.maximum(gate_rgb, 1.0) / 255.0) ** 2.2
    vals = []
    for im in images:
        w = im.shape[1]
        lin = (im[:, w // 10:w - w // 10].astype(np.float64) / 255.0) ** 2.2 / gl
        m = lin.mean(axis=2)
        ok = (m > 0.02) & (m < 0.9)  # film, not gate or opaque
        if ok.sum() > 100:
            vals.append(((lin.std(axis=2) / np.maximum(m, 1e-6))[ok]))
    if not vals:
        return False, -1.0
    c = float(np.median(np.concatenate(vals)))
    return c < MONO_CHROMA, c


def gate_colour(img8: np.ndarray) -> np.ndarray:
    """The lamp's colour as seen through the empty gate (8-bit), from window 1's brightest rows."""
    w = img8.shape[1]
    c = img8[:, w // 10:w - w // 10].astype(np.float64)
    m = c.mean(axis=(1, 2))
    return c[m >= 0.97 * m.max()].reshape(-1, 3).mean(axis=0)


def gate_rows(img8: np.ndarray, level: float) -> np.ndarray:
    """Rows that are empty gate: uniform and as bright as the gate."""
    c = img8[:, img8.shape[1] // 10:img8.shape[1] - img8.shape[1] // 10].astype(np.float64)
    return uniform_rows(img8) & (c.mean(axis=(1, 2)) >= GATE_LEVEL * level)


def runs(mask: np.ndarray) -> list[tuple[int, int]]:
    """[start, end) index runs where mask is True."""
    m = np.concatenate(([False], np.asarray(mask, bool), [False]))
    d = np.flatnonzero(m[1:] != m[:-1])
    return list(zip(d[0::2].tolist(), d[1::2].tolist()))


def _gray(img8: np.ndarray) -> np.ndarray:
    """Grey levels (float) of the middle 80% of the width."""
    w = img8.shape[1]
    c = img8[:, w // 10: w - w // 10].astype(np.float64)
    return c.mean(axis=2) if c.ndim == 3 else c


def _ncc(a: np.ndarray, b: np.ndarray) -> float:
    """Normalised cross-correlation of two equal-sized arrays (-1..1; 0 if either is flat)."""
    a = a - a.mean()
    b = b - b.mean()
    den = float(np.sqrt((a * a).sum() * (b * b).sum()))
    return float((a * b).sum() / den) if den > 0 else 0.0


def find_overlap(above: np.ndarray, below: np.ndarray, min_rows: int, max_rows: int) -> tuple[int, float]:
    """Rows by which the end of `above` repeats at the start of `below` (best normalised correlation)."""
    A, B = _gray(above), _gray(below)
    best = (0, -1.0)
    for o in range(max(1, min_rows), min(max_rows, len(A), len(B)) + 1):
        s = _ncc(A[-o:], B[:o])
        if s > best[1]:
            best = (o, s)
    return best


def survey_overlap(images: list[np.ndarray], pitch: int, unit_mm: float) -> tuple[int, float]:
    """Window 1 / 2 overlap from the survey images: (units, correlation); score -1 if one window."""
    if len(images) < 2:
        return 0, -1.0
    rows_mm = pitch * unit_mm
    o, score = find_overlap(images[0], images[1], int(MIN_OVERLAP_MM / rows_mm), images[0].shape[0] // 2)
    if score >= OVERLAP_MIN_SCORE:
        log.info("window 1 overlaps window 2 by %d rows (%.1f mm, correlation %.3f)", o, o * rows_mm, score)
    return o * pitch, score


def analyse(images: list[np.ndarray], window_height: int, pitch: int, unit_mm: float,
            overlap12: int | None = None, overlap12_known: bool = True, starts: dict | None = None,
            unlocated: set | None = None, mono: bool | None = None) -> Layout:
    """Find where the pictures are from survey images of windows 1, 2, ... (8-bit gamma RGB).

    `overlap12` (units) if already measured; otherwise it is taken from the survey images,
    and 0 (end to end, not known) if they don't show it.
    """
    if overlap12 is None:
        overlap12, score = survey_overlap(images, pitch, unit_mm)
        if score < OVERLAP_MIN_SCORE:
            overlap12, overlap12_known = 0, len(images) < 2
            if len(images) >= 2:
                log.warning("no overlap found between windows 1 and 2 (best correlation %.3f); "
                            "joining them end to end", score)
    lay = Layout(windows=[], window_height=window_height, overlap12=overlap12, overlap12_known=overlap12_known,
                 starts=dict(starts or {}), unlocated=set(unlocated or ()))
    for k, img in enumerate(images, start=1):
        lay.windows.append(SurveyWindow(index=k, start=lay.window_start(k), pitch=pitch, image=img))

    if mono is None:
        mono, chroma = monochrome(images, gate_colour(images[0]))
    lay.monochrome = mono
    if mono:
        gate = gate_level(images[0])
        level = clear_level(images, gate)

    # One row flag per survey row along the strip; where windows overlap, the later window wins.
    pos, flag = [], []
    for w in lay.windows:
        u = uniform_rows(w.image)
        if mono:
            u = u | clear_rows(w.image, level, gate)
        for r, v in enumerate(u):
            p = w.start + r * pitch
            if pos and p < pos[-1] + pitch:
                # overlap with the previous window: drop the earlier rows covering this position
                while pos and pos[-1] >= p:
                    pos.pop(); flag.pop()
            pos.append(p); flag.append(bool(v))
    pos_a = np.array(pos)
    flag_a = np.array(flag)

    # Close short uniform runs inside a picture, then take long non-uniform runs as pictures.
    min_gap = max(1, int(round(MIN_GAP_MM / (pitch * unit_mm))))
    content = ~flag_a
    for a, b in runs(flag_a):
        if b - a < min_gap and a > 0 and b < len(flag_a):
            content[a:b] = True
    n = 0
    for a, b in runs(content):
        length_mm = (b - a) * pitch * unit_mm
        if length_mm < MIN_PICTURE_MM:
            continue
        n += 1
        pic = Picture(number=n, start=int(pos_a[a]), end=int(pos_a[b - 1]) + pitch)
        if length_mm > LONG_PICTURE_MM:
            log.warning("picture %d is %.1f mm long: possibly two pictures with no visible gap", n, length_mm)
        if not lay.overlap12_known and pic.start < window_height < pic.end:
            log.warning("picture %d spans windows 1 and 2, whose overlap couldn't be measured: its join "
                        "there may be off and the picture a little too long or short", n)
        lay.pictures.append(pic)
    return lay


def metering_rows(lay: Layout, pic: Picture, part: Part) -> tuple[int, int]:
    """Rows (ymin, ymax, window units) of `part` to meter `pic` on.

    The part's rows inside its window, without empty gate (real 2026-12-12: a picture
    1.4 mm into window 1 had its margin over the gate and came out 3x too dark). The clear
    film in the margins stays in: metered on the picture alone, a negative's clear base
    clipped (real: R up to 2.9% of the picture), and negative conversion needs it.
    """
    pitch = lay.windows[0].pitch if lay.windows else 10
    edge = 2 * pitch
    lo, hi = part.ymin, min(part.ymax, lay.window_height - 1)
    w = next((v for v in lay.windows if v.index == part.window), None)
    if w is not None and lay.gate_level:
        # rows with gate in any part: the strip's end isn't cut straight (real 2026-12-12:
        # ~0.4 mm of rows part gate, part film; metered on them, a frame got half the
        # exposure it needed)
        g = gate_rows(w.image, lay.gate_level) | (_row_pct(w.image, 90) >= GATE_LEVEL * lay.gate_level)
        at = lambda y: bool(g[min(max(y // pitch, 0), len(g) - 1)])
        if at(lo):
            while lo <= hi and at(lo):
                lo += pitch
            lo += edge
        if at(hi):
            while hi >= lo and at(hi):
                hi -= pitch
            hi -= edge
    if hi - lo < 4 * edge:  # hardly anything left: the picture alone
        ws = lay.window_start(part.window)
        lo = max(part.ymin, pic.start - ws + edge)
        hi = min(part.ymax, pic.end - ws - 1 - edge, lay.window_height - 1)
    return lo, hi


def _isotropic(img: np.ndarray, ratio: float = 0.1) -> bool:
    """Whether a block has detail both along and across its rows, like grain or a picture.

    A straight edge across the film (clear film meeting the empty gate, a picture's end)
    only varies down the rows: it matches any other such edge at any sideways shift, so
    a block like that can't locate a window (seen in the simulator, correlation 0.93).
    Real: grain blocks 1.0-1.3 (across / down), grain with a picture edge 0.25, a straight
    edge 0.01.
    """
    d = _detail(img)
    across = float((np.diff(d, axis=1) ** 2).mean())
    down = float((np.diff(d, axis=0) ** 2).mean())
    return across >= ratio * down and down >= ratio * across


def measure_overlap(cs: Coolscan, s0: ScanSettings, read_scan, k: int = 2) -> tuple[int, int, float]:
    """How far window k's start lies before window k-1's end, measured on film grain at full
    resolution: (units, dx, score). Negative units: window k starts after that end.

    Scans the last OVERLAP12_MAX units of window k-1 (plus LAST_WINDOW_LIMIT past its end,
    which it still captures) and window k's first rows, and looks for blocks of window k
    in window k-1.
    """
    i = cs.info
    H = i.boundaryy
    ext = LAST_WINDOW_LIMIT
    full = replace(s0, preview=False, resolution=i.resx_max, depth=i.maxbits, frame=k - 1,
                   ymin=H - OVERLAP12_MAX, ymax=H - 1 + ext, autofocus=False)
    g2 = cs.geometry(replace(full, frame=k, ymin=None, ymax=None))
    cs.autofocus(g2.focusx, g2.focusy)
    full.focus = cs.focus
    a, g = read_scan(cs, full)
    b, _ = read_scan(cs, replace(full, frame=k, ymin=0, ymax=3 * FINE_BLOCK * g.pitchy - 1))
    W = a.shape[1]
    c0 = max(0, (W - FINE_COLUMNS) // 2)
    a, b = a[:, c0:c0 + FINE_COLUMNS], b[:, c0:c0 + FINE_COLUMNS]
    xs = -(-SIDEWAYS_TOLERANCE // g.pitchx) + 1
    n = a.shape[0]
    best = (0, 0, -1.0)
    for s in range(0, b.shape[0] - FINE_BLOCK + 1, FINE_BLOCK):
        lo, hi = FINE_BLOCK, n  # block rows (in a) from its start back from the end
        o, dx, score = register(a, b[s:s + FINE_BLOCK], (lo + hi) // 2 + 1, (hi - lo) // 2, xs)
        # block row 0 is window k-1 row (H + ext) - o*pitch, = window k row s
        units = H + ext - o * g.pitchy - s * g.pitchy
        units = H - units  # window k row 0 lies `units` before window k-1's end
        if abs(dx) < xs and _isotropic(b[s:s + FINE_BLOCK]) and score > best[2]:
            best = (units, dx, score)
    return best



def plan(lay: Layout, pic: Picture, margin: int, register_rows: int, pitch: int = 1) -> list[Part]:
    """Windows and rows to scan for one picture, `margin` units beyond each end.

    Where a window overlaps what the previous part already covers (window 1 / 2),
    the part starts `register_rows` units early so the join can be registered.
    `pitch` is the scan's units per row: a part that runs to its window's end
    starts a whole number of rows before it, so its last row ends exactly where
    the next window begins and the rows on both sides of an end-to-end join are
    on one grid.
    """
    a, b = pic.start - margin, pic.end + margin
    parts: list[Part] = []
    covered = a
    k = 1
    # Only windows the survey found film in: past them the scanner reports no film
    # (real SA-21, 2026-12-12: a strip ending right at its last picture had no window 5).
    last_film = max((w.index for w in lay.windows), default=None)
    while True:
        ws = lay.window_start(k)
        if ws >= b or (last_film is not None and k > last_film):
            break
        we = ws + lay.window_height
        if not parts and lay.window_start(k + 1) <= a and (last_film is None or k + 1 <= last_film):
            # the next window holds the picture's start too: don't scan a sliver here and join
            # it on (real 2026-12-12: a picture 0.35 mm before window 1's end, 2.5 mm overlap)
            k += 1
            continue
        lo, hi = max(a, ws, covered), min(b, we)
        if hi > lo:
            register = bool(parts) and ws < covered
            if register:
                lo = max(ws, covered - register_rows)
                tol = 2 * lay.windows[0].pitch if lay.windows else 20  # survey accuracy
            else:
                tol = 0
            if hi == we and pitch > 1:
                lo = max(ws, hi - -(-(hi - lo) // pitch) * pitch)
            parts.append(Part(window=k, ymin=lo - ws, ymax=hi - ws - 1, start=lo, register=register, tolerance=tol))
            covered = hi
        k += 1
    if not parts:
        raise ValueError(f"picture {pic.number} is outside the scanned windows")
    # A part that runs to its window's end is extended so the join has an overlap to
    # register on (windows 3, ... overlap by only ~18 units on their own).
    for p, nxt in zip(parts, parts[1:]):
        if p.ymax == lay.window_height - 1:
            p.ymax += END_EXTENSION
            nxt.register = True
            nxt.tolerance = max(nxt.tolerance, EXTENSION_TOLERANCE)
    end = lay.window_start(parts[-1].window) + parts[-1].ymax + 1
    if b > end and parts[-1].window == last_film and parts[-1].ymax == lay.window_height - 1:
        # the picture runs past the last window with film: keep what that window captures
        parts[-1].ymax = lay.window_height - 1 + LAST_WINDOW_LIMIT
        parts[-1].cut_end = max(0, b - (end + LAST_WINDOW_LIMIT))
        # The survey only sees up to the window's end: a picture that reaches it may go on
        # (real 2026-12-12: picture 4 ran to the strip's end, window 5 had no film).
        pitch_s = lay.windows[-1].pitch if lay.windows else 10
        parts[-1].open_end = pic.end >= end - 2 * pitch_s
        return parts
    tail = parts[-1]
    if (len(parts) > 1 and tail.window in lay.unlocated
            and parts[-2].ymax >= lay.window_height - 1):
        prev = parts[-2]
        prev.ymax = lay.window_height - 1 + LAST_WINDOW_LIMIT
        prev_end = lay.window_start(prev.window) + prev.ymax + 1
        parts.pop()
        prev.cut_end = max(0, b - prev_end)
    return parts


def _detail(img: np.ndarray) -> np.ndarray:
    """Band-passed log brightness: fine detail (grain, edges) for registration.

    Log makes it independent of gain, and subtracting a local mean removes the
    brightness gradient of the darkened rows past a window's end.
    """
    full = _full(img)
    g = np.log(img[..., :3].astype(np.float64).mean(axis=2) + full / 1000.0)
    return _box(g, 1) - _box(g, 8)


def _box(z: np.ndarray, k: int) -> np.ndarray:
    """Mean over a (2k+1)^2 square, edges repeated (summed-area table)."""
    c = np.cumsum(np.cumsum(np.pad(z, ((k + 1, k), (k + 1, k)), mode="edge"), axis=0), axis=1)
    return (c[2 * k + 1:, 2 * k + 1:] - c[:-2 * k - 1, 2 * k + 1:] - c[2 * k + 1:, :-2 * k - 1]
            + c[:-2 * k - 1, :-2 * k - 1]) / (2 * k + 1) ** 2


def register(prev: np.ndarray, new: np.ndarray, pred: int, search: int, xsearch: int) -> tuple[int, int, float]:
    """Find how the start of `new` lies on the end of `prev`.

    Returns (overlap rows, dx, score): `new` row 0 is `prev` row len(prev) - overlap,
    and `new` column c shows the film of `prev` column c + dx. A fixed-size block from
    the start of `new` is slid along `prev` (correlating overlaps of different lengths
    would favour short ones). Score is -1 if the overlap is too small to try.
    """
    block = min(pred - search, new.shape[0])
    if block < 3:
        return pred, 0, -1.0
    a, b = _detail(prev), _detail(new[:block])
    W = new.shape[1]
    m = xsearch + max(4, W // 10)  # ignore the film edges and keep every shift inside the image
    ref = b[:, m:W - m]
    ref = ref - ref.mean()
    rn = np.sqrt((ref * ref).sum())
    if rn <= FLAT_DETAIL * np.sqrt(ref.size):
        # No detail at all (flat clear film in the simulator; real film has grain ~1e-2):
        # correlating rounding noise gave "matches" of 0.3-0.5 and a 6 px sideways shift.
        return pred, 0, 0.0
    best = (pred, 0, -1.0)
    for cand in range(max(block, pred - search), min(pred + search, prev.shape[0]) + 1):
        t = prev.shape[0] - cand
        rows = a[t:t + block]
        for dx in range(-xsearch, xsearch + 1):
            win = rows[:, m + dx:W - m + dx]
            win = win - win.mean()
            d = np.sqrt((win * win).sum()) * rn
            score = float((win * ref).sum() / d) if d > 0 else 0.0
            if score > best[2]:
                best = (cand, dx, score)
    return best


def smear_start(img: np.ndarray, first: int) -> int:
    """First row of trailing smear, searching back to row `first`; len(img) if none.

    Past what its slot captures, the real scanner repeats the last line (with fresh
    noise). Smear rows match the last row in mean brightness (within 0.3%) and in
    detail along the row (correlation 0.9 or more). At least 4 rows count as smear.
    """
    a = img[..., :3].astype(np.float64).mean(axis=2)
    W = a.shape[1]
    c = a[:, W // 10:W - W // 10]
    k = np.ones(15) / 15
    last = c[-1]
    lm = last.mean()
    dl = last - np.convolve(last, k, "same")
    nl = np.sqrt((dl * dl).sum())
    r = c.shape[0]
    while r - 1 > first:
        row = c[r - 2]
        d = row - np.convolve(row, k, "same")
        nd = np.sqrt((d * d).sum())
        corr = (d * dl).sum() / (nd * nl) if nd * nl > 0 else 1.0
        if abs(row.mean() - lm) > 0.003 * max(lm, 1e-9) or corr < 0.9:
            break
        r -= 1
    r -= 1
    return r if c.shape[0] - r >= 4 else img.shape[0]


def join(pieces: list[tuple[Part, np.ndarray]], pitch: int, window_height: int, pitch_x: int | None = None,
         info: dict | None = None) -> np.ndarray:
    """Join scanned parts (rows at `pitch` units) into one picture.

    Where a part overlaps the previous one, it is registered on that overlap (rows
    and sideways shift, within the part's tolerance) and replaces the overlapping
    rows of the previous part, so no row past a window's nominal end is kept where
    the next window has the film. If the next window starts after the previous
    one's end (film skipped), the previous part's extra rows fill the gap, scaled
    to the next window's brightness. The result is cropped to the columns every
    part covers.

    `info`, if given, gets "rows": the (first, stop) rows used from each part,
    "dx": each part's column offset against the first part (part column c shows
    the film of first-part column c + dx), and "cols": the (lo, hi) first-part
    columns kept.
    """
    pitch_x = pitch_x or pitch
    trimmed = []
    for part, img in pieces:
        nominal = max(1, -(-(window_height - part.ymin) // pitch))
        n = smear_start(img, nominal)
        if n < img.shape[0]:
            log.warning("window %d repeats its last line from %d units past its end; dropping %d row(s)",
                        part.window, part.ymin + n * pitch - window_height, img.shape[0] - n)
            img = img[:n]
        trimmed.append((part, img))
    pieces = trimmed
    imgs = [img for _, img in pieces]
    used = [[0, img.shape[0]] for img in imgs]
    offs = [0]
    gains: list[tuple] = []  # (part, first gap row, per-channel loss rate, part ymin)
    end = pieces[0][0].start + imgs[0].shape[0] * pitch  # strip position after the previous part's last row
    for j in range(1, len(pieces)):
        part, img = pieces[j]
        prev_part, prev = pieces[j - 1]
        o, dx = 0, 0
        if part.register:
            pred = int(round((end - part.start) / pitch))  # predicted overlap in rows
            search = -(-part.tolerance // pitch) + 1
            xsearch = -(-SIDEWAYS_TOLERANCE // pitch_x) + 1
            o, dx, score = register(prev, img, pred, search, xsearch)
            if score < 0:
                o, dx = pred, 0
                log.info("join at window %d: overlap too small to register at this resolution; "
                         "using the predicted %d rows", part.window, pred)
            elif score < JOIN_MIN_SCORE:
                log.warning("join at window %d: weak match (correlation %.3f); using the predicted overlap",
                            part.window, score)
                o, dx = pred, 0
            else:
                log.info("join at window %d: overlap %d rows (predicted %d), sideways %+d px, correlation %.3f",
                         part.window, o, pred, dx, score)
            o = max(0, min(o, img.shape[0], used[j - 1][1] - used[j - 1][0]))
        # The new part replaces the overlap; rows of the previous part past its window's
        # nominal end that the new part doesn't cover are a gap fill: match their brightness.
        stop = prev.shape[0] - o
        nominal = max(0, -(-(window_height - prev_part.ymin) // pitch))  # rows inside the window
        if stop > nominal and o > 0:
            # Light lost past the end grows with the distance d (units): f(d) = 1 - rate * d
            # (real: ~0.004-0.005 per unit up to +32 with SANE's 4351 spacing; ~0.0006 with
            # 4332, see END_FALLOFF). Estimate the rate per channel from
            # the first overlap rows, where both windows show the same film.
            W = img.shape[1]
            m = abs(dx) + max(4, W // 10)
            rates = []
            for i in range(min(8, o)):
                d = prev_part.ymin + (stop + i) * pitch - window_height + 1
                if d <= 0:
                    continue
                a = np.median(prev[stop + i, m + dx:W - m + dx].astype(np.float64), axis=0)
                b = np.median(img[i, m:W - m].astype(np.float64), axis=0)
                rates.append((1.0 - a / np.maximum(b, 1e-6)) / d)
            rate = np.median(np.array(rates), axis=0) if rates else np.zeros(img.shape[2])
            gains.append((j - 1, nominal, rate, prev_part.ymin))
            log.info("join at window %d: %d row(s) of film skipped between windows; filled from window %d "
                     "(light loss past its end %s per unit)", part.window, stop - nominal, prev_part.window,
                     "/".join(f"{v:.4f}" for v in np.atleast_1d(rate)))
        used[j - 1][1] = stop
        offs.append(offs[-1] + dx)
        end = part.start + img.shape[0] * pitch
    W = imgs[0].shape[1]
    lo, hi = max(0, max(offs)), W + min(0, min(offs))
    out = []
    for j, img in enumerate(imgs):
        a, b = used[j]
        seg = img[a:b, lo - offs[j]:hi - offs[j]]
        if j == len(imgs) - 1:
            # rows past this window's end that no later window replaced: undo the
            # typical light loss there
            nominal = max(0, -(-(window_height - pieces[j][0].ymin) // pitch))
            if b > nominal:
                gains.append((j, nominal, np.full(img.shape[2], END_FALLOFF), pieces[j][0].ymin))
        for (pj, first, rate, ymin) in gains:
            if pj == j and b > first:
                r0 = max(first, a)
                d = ymin + np.arange(r0, b) * pitch - window_height + 1
                gain = 1.0 / np.clip(1.0 - np.outer(d, rate), 0.2, None)
                seg = seg.copy()
                fix = seg[r0 - a:].astype(np.float64) * gain[:, None, :]
                seg[r0 - a:] = np.clip(np.round(fix), 0, _full(img)).astype(seg.dtype)
        out.append(seg)
    if info is not None:
        info["rows"] = [tuple(u) for u in used]
        info["dx"] = offs
        info["cols"] = (lo, hi)
    return np.concatenate(out, axis=0)


def _full(img: np.ndarray) -> int:
    """Full-scale value of the image's dtype (16- or 8-bit)."""
    return 65535 if img.dtype == np.uint16 else 255


# ---------------------------------------------------------------------- scanning
def survey(cs: Coolscan, base: ScanSettings, read_scan, dpi: int | None = None) -> Layout:
    """Quick previews of every window with one exposure, then analyse().

    `read_scan(cs, settings) -> (img, geometry)` does the actual scan.
    Stops at the first window with no film or the first one that ends in empty gate.
    """
    from .metering import looks_empty, meter_exposure

    i = cs.info
    s0 = replace(base, preview=True, negative=False, infrared=False, samples_per_scan=1, frame=1, subframe_mm=0.0,
                 ymin=None, ymax=None, autofocus=False, preview_resolution=dpi or max(i.resx_max // 10, i.resx_min))
    # Meter on window 1: it includes the empty gate before the strip, the brightest
    # thing there is, so nothing clips in any window.
    s0.exposure_rgb = meter_exposure(cs, s0)
    s0.exposure = 1.0
    images = []
    pitch = None
    last = None  # window holding the strip's end (ends in empty gate)
    for k in range(1, max(1, i.n_frames) + 1):
        s = replace(s0, frame=k)
        try:
            img, g = read_scan(cs, s)
        except NoFilmError:
            log.info("survey: no film in window %d", k)
            break
        if looks_empty(img, 255):
            log.info("survey: window %d is all black (no film)", k)
            break
        pitch = g.pitchy
        img8 = gamma_8bit(img[..., :3], 255)
        images.append(img8)
        if k == 1:
            level = gate_level(img8)
        tail = runs(gate_rows(img8, level))
        if tail and tail[-1][1] == img8.shape[0] and tail[-1][1] - tail[-1][0] > img8.shape[0] // 2:
            log.info("survey: window %d ends in empty gate; end of the strip", k)
            last = k
            break
    if not images:
        raise NoFilmError("no film found in any window")
    o12, score = survey_overlap(images, pitch, i.unit_mm)
    known = True
    if len(images) >= 2 and score < OVERLAP_MIN_SCORE:
        units, dx, fine = measure_overlap(cs, s0, read_scan, 2)
        if fine >= FINE_MIN_SCORE:
            o12 = units
            log.info("window 1 overlaps window 2 by %d units (%.2f mm; measured on film grain at full "
                     "resolution, sideways %+d px, correlation %.3f; the survey couldn't: %.3f)",
                     units, units * i.unit_mm, dx, fine, score)
        else:
            o12, known = 0, False
            # only matters for a picture spanning windows 1 and 2: analyse() warns about those
            log.info("the overlap of windows 1 and 2 couldn't be measured (survey %.3f, film grain %.3f: "
                     "probably clear film there); assuming they meet end to end", score, fine)
    H = i.boundaryy
    starts, unlocated = {}, set()
    for k in LOCATE_WINDOWS:
        if len(images) < k:
            continue
        prev = Layout(windows=[], window_height=H, overlap12=o12, starts=starts).window_start(k - 1)
        o, sc = find_overlap(images[k - 2], images[k - 1], int(MIN_OVERLAP_MM / (pitch * i.unit_mm)),
                             images[k - 2].shape[0] // 2)
        if sc >= OVERLAP_MIN_SCORE:
            starts[k] = prev + H - o * pitch
            log.info("window %d starts %d units before window %d's end (survey, correlation %.3f)",
                     k, o * pitch, k - 1, sc)
            continue
        units, dx, fine = measure_overlap(cs, s0, read_scan, k)
        if fine >= FINE_MIN_SCORE:
            starts[k] = prev + H - units
            log.info("window %d starts %d units before window %d's end (film grain at full resolution, "
                     "sideways %+d px, correlation %.3f)", k, units, k - 1, dx, fine)
        else:
            unlocated.add(k)
            log.info("window %d couldn't be located against window %d (survey %.3f, film grain %.3f)",
                     k, k - 1, sc, fine)
    lay = analyse(images, H, pitch, i.unit_mm, overlap12=o12, overlap12_known=known, starts=starts,
                  unlocated=unlocated)
    lay.last_window = last
    lay.gate_level = level
    return lay
