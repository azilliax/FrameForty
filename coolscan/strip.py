"""Whole pictures from a film strip (SA-21) by joining scan windows.

The LS-40 + SA-21 scans a strip in fixed windows ("frames") that don't line up
with the pictures (real hardware, 2026-12-09/10, 4-frame negative strip):

* windows 2, 3, ... follow each other with no overlap and at most ~0.2 mm
  missing, but every picture starts ~6.5 mm into its window, so ~5 mm of it
  lands at the top of the next window;
* window 1 is placed from the strip's leading edge and overlaps window 2 by
  ~4.4 mm (50 rows at 290 dpi);
* the scanner only captures inside a window's own slot (past its end it repeats
  the last line), so a shifted window can't reach the rest of the picture.

So a picture is scanned as one part per window it touches, all with the same
exposure and focus, and the parts are joined: end to end where windows meet,
and registered by correlation where they overlap (window 1 / window 2).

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
UNIFORM_STD = 6.0        # a row is "uniform" (gap, clear base, empty gate) below this std
MIN_GAP_MM = 0.5         # shorter uniform runs inside a picture are ignored
MIN_PICTURE_MM = 20.0    # shorter non-uniform runs are edges/noise, not pictures
LONG_PICTURE_MM = 45.0   # longer than this: probably two pictures with no visible gap
MIN_OVERLAP_MM = 1.0     # window 1 / window 2 overlap search range
OVERLAP_MIN_SCORE = 0.95


@dataclass
class SurveyWindow:
    index: int           # window ("frame") number, 1-based
    start: int           # position of its first row along the strip (units)
    pitch: int           # units per survey row
    image: np.ndarray    # 8-bit gamma-encoded RGB survey image

    @property
    def end(self) -> int:
        return self.start + self.image.shape[0] * self.pitch


@dataclass
class Picture:
    number: int
    start: int  # units along the strip
    end: int    # exclusive

    def length_mm(self, unit_mm: float) -> float:
        return (self.end - self.start) * unit_mm


@dataclass
class Part:
    window: int
    ymin: int        # units, relative to the window's own start
    ymax: int        # inclusive
    start: int       # units along the strip (= window start + ymin)
    register: bool   # overlaps the previous part physically: join by correlation


@dataclass
class Layout:
    windows: list[SurveyWindow]
    window_height: int  # units
    overlap12: int      # units window 1 overlaps window 2 (0 = none found)
    pictures: list[Picture] = field(default_factory=list)

    def window(self, k: int) -> SurveyWindow:
        return next(w for w in self.windows if w.index == k)

    def window_start(self, k: int) -> int:
        """Start of window k along the strip, also for windows not surveyed."""
        if k == 1:
            return 0
        return self.window_height - self.overlap12 + (k - 2) * self.window_height


# ---------------------------------------------------------------------- analysis
def uniform_rows(img8: np.ndarray, std: float = UNIFORM_STD) -> np.ndarray:
    """Rows that are uniform across the film (gap between pictures, clear base, empty gate).

    Only the middle 80% of the width is used, so film edges and the adapter don't count.
    """
    w = img8.shape[1]
    c = img8[:, w // 10: w - w // 10].astype(np.float64)
    gray = c.mean(axis=2) if c.ndim == 3 else c
    return gray.std(axis=1) < std


def runs(mask: np.ndarray) -> list[tuple[int, int]]:
    """[start, end) index runs where mask is True."""
    m = np.concatenate(([False], np.asarray(mask, bool), [False]))
    d = np.flatnonzero(m[1:] != m[:-1])
    return list(zip(d[0::2].tolist(), d[1::2].tolist()))


def _gray(img8: np.ndarray) -> np.ndarray:
    w = img8.shape[1]
    c = img8[:, w // 10: w - w // 10].astype(np.float64)
    return c.mean(axis=2) if c.ndim == 3 else c


def _ncc(a: np.ndarray, b: np.ndarray) -> float:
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


def analyse(images: list[np.ndarray], window_height: int, pitch: int, unit_mm: float) -> Layout:
    """Find where the pictures are from survey images of windows 1, 2, ... (8-bit gamma RGB)."""
    overlap12 = 0
    if len(images) >= 2:
        rows_mm = pitch * unit_mm
        o, score = find_overlap(images[0], images[1], int(MIN_OVERLAP_MM / rows_mm), images[0].shape[0] // 2)
        if score >= OVERLAP_MIN_SCORE:
            overlap12 = o * pitch
            log.info("window 1 overlaps window 2 by %d rows (%.1f mm, correlation %.3f)", o, o * rows_mm, score)
        else:
            log.warning("no overlap found between windows 1 and 2 (best correlation %.3f); "
                        "joining them end to end", score)
    lay = Layout(windows=[], window_height=window_height, overlap12=overlap12)
    for k, img in enumerate(images, start=1):
        lay.windows.append(SurveyWindow(index=k, start=lay.window_start(k), pitch=pitch, image=img))

    # One row flag per survey row along the strip; where windows overlap, the later window wins.
    pos, flag = [], []
    for w in lay.windows:
        u = uniform_rows(w.image)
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
        lay.pictures.append(pic)
    return lay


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
    while True:
        ws = lay.window_start(k)
        if ws >= b:
            break
        we = ws + lay.window_height
        lo, hi = max(a, ws, covered), min(b, we)
        if hi > lo:
            register = bool(parts) and ws < covered
            if register:
                lo = max(ws, covered - register_rows)
            if hi == we and pitch > 1:
                lo = max(ws, hi - -(-(hi - lo) // pitch) * pitch)
            parts.append(Part(window=k, ymin=lo - ws, ymax=hi - ws - 1, start=lo, register=register))
            covered = hi
        k += 1
    if not parts:
        raise ValueError(f"picture {pic.number} is outside the scanned windows")
    return parts


def join(pieces: list[tuple[Part, np.ndarray]], pitch: int, search_rows: int) -> np.ndarray:
    """Join scanned parts (rows at `pitch` units) into one picture."""
    out = pieces[0][1]
    end = pieces[0][0].start + out.shape[0] * pitch  # strip position after the last joined row
    for part, img in pieces[1:]:
        if not part.register:
            out = np.concatenate([out, img], axis=0)
        else:
            pred = int(round((end - part.start) / pitch))  # predicted overlap in rows
            best = (pred, -1.0)
            ref = gamma_8bit(out[..., :3], _full(out))
            new = gamma_8bit(img[..., :3], _full(img))
            for o in range(max(1, pred - search_rows), min(pred + search_rows, img.shape[0] - 1, out.shape[0]) + 1):
                s = _ncc(_gray(ref[-o:]), _gray(new[:o]))
                if s > best[1]:
                    best = (o, s)
            o, score = best
            if score < 0.8:
                log.warning("join at window %d: weak match (correlation %.3f); using the predicted overlap",
                            part.window, score)
                o = pred
            else:
                log.info("join at window %d: overlap %d rows (predicted %d, correlation %.3f)",
                         part.window, o, pred, score)
            out = np.concatenate([out, img[o:]], axis=0)
        end = part.start + img.shape[0] * pitch
    return out


def _full(img: np.ndarray) -> int:
    return 65535 if img.dtype == np.uint16 else 255


# ---------------------------------------------------------------------- scanning
def survey(cs: Coolscan, base: ScanSettings, read_scan, dpi: int | None = None) -> Layout:
    """Quick previews of every window with one exposure, then analyse().

    `read_scan(cs, settings) -> (img, geometry)` does the actual scan.
    Stops at the first window with no film or the first one that ends in empty gate.
    """
    from .metering import looks_empty, meter_exposure

    i = cs.info
    s0 = replace(base, preview=True, infrared=False, samples_per_scan=1, frame=1, subframe_mm=0.0,
                 ymin=None, ymax=None, autofocus=False, preview_resolution=dpi or max(i.resx_max // 10, i.resx_min))
    # Meter on window 1: it includes the empty gate before the strip, the brightest
    # thing there is, so nothing clips in any window.
    s0.exposure_rgb = meter_exposure(cs, s0)
    s0.exposure = 1.0
    images = []
    pitch = None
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
        tail = runs(uniform_rows(img8))
        if tail and tail[-1][1] == img8.shape[0] and tail[-1][1] - tail[-1][0] > img8.shape[0] // 2:
            log.info("survey: window %d ends in empty gate; end of the strip", k)
            break
    if not images:
        raise NoFilmError("no film found in any window")
    return analyse(images, i.boundaryy, pitch, i.unit_mm)
