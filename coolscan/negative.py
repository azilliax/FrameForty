"""Colour negative conversion: orange-mask removal and inversion.

Input is the scanner's linear RGB of the uninverted negative (the raw scan, which is
kept as the archival file). Output is a linear positive in [0, 1] for color.py, which
then sets per-channel black and white points and balances the midtones, as for slides.

1. Film base. A colour negative's base carries an orange mask (real LS-40, 2026-12-12:
   raw (56500, 28300, 15850) at the strip's exposure). It is measured on clear film:
   rows across the picture that are uniform (within 8%) and orange (blue below 80% of
   red), such as the gaps between pictures in a strip scan's margins. Without those,
   the 99.5th percentile of the film area (the least dense film there is) stands in.
2. Density above base per channel, D = log10(base / value). Dividing by the base
   removes the mask: unexposed film becomes D = 0 in every channel.
3. Positive = 10^(D / gamma), the scene's relative exposure: the film's density grows
   with gamma (about 0.6 for colour negative film) times log exposure. The per-channel
   differences in gamma and the remaining colour cast are left to color.py.

Outside the film window (the adapter edges, which are nearly opaque and would invert
to the brightest white) the positive is 0. This is the usual "divide by the base,
invert in log space" method, not a copy of any scanner software.
"""
from __future__ import annotations

from dataclasses import dataclass

import numpy as np

from .color import film_window

FILM_GAMMA = 0.6       # colour negative film: density per unit log exposure
BW_GAMMA = 0.65        # black-and-white negative film, typical development
BASE_UNIFORM = 0.08    # clear film rows: spread / level below this (real: 0.03-0.06)
BASE_ORANGE = 0.8      # ... and blue below this fraction of red (real base: 0.28; gate: >1)
BASE_MIN_ROWS = 10     # fewer clear rows than this: use the percentile fallback


@dataclass
class NegativeResult:
    """How the film base was measured, for the processing description."""
    base: tuple          # film base per channel (raw scale)
    base_rows: int       # clear-film rows it was measured on (0: percentile fallback)

    def describe(self) -> str:
        b = ", ".join(f"{v:.0f}" for v in self.base)
        how = f"{self.base_rows} clear-film rows" if self.base_rows else "brightest film (no clear rows)"
        return f"film base ({b}) from {how}"


def film_base(rgb: np.ndarray, window: np.ndarray | None = None, orange: bool = True) -> tuple[np.ndarray, int]:
    """The film base's colour (raw scale) and the number of clear rows it came from.

    `orange`: colour negative (clear rows must be orange). Black-and-white: clear rows are
    the clear film's plateau (see clear_film_rows).
    """
    if not orange:
        a = rgb[..., :3].astype(np.float64)
        rows = clear_film_rows(a)
        W = a.shape[1]
        med = np.median(a[:, W // 10:W - W // 10], axis=1)
        if len(rows) >= BASE_MIN_ROWS:
            return np.median(med[rows], axis=0), len(rows)
        win = window if window is not None else film_window(a)
        return np.percentile(a[win], 99.5, axis=0), 0
    a = rgb[..., :3].astype(np.float64)
    W = a.shape[1]
    c = a[:, W // 10:W - W // 10]
    med = np.median(c, axis=1)
    spread = (c.std(axis=1) / np.maximum(med, 1e-9)).max(axis=1)
    rows = np.flatnonzero((spread < BASE_UNIFORM) & (med[:, 2] < BASE_ORANGE * med[:, 0]) & (med.min(axis=1) > 0))
    if len(rows) >= BASE_MIN_ROWS:
        return np.median(med[rows], axis=0), len(rows)
    win = window if window is not None else film_window(a)
    return np.percentile(a[win], 99.5, axis=0), 0


def invert(rgb: np.ndarray, gamma: float | None = None, mono: bool = False) -> tuple[np.ndarray, NegativeResult]:
    """Linear positive (float32, 0 outside the film window) from a linear negative scan.

    `mono`: black-and-white film. The base is then measured on clear rows of any colour,
    and the density is averaged over the three channels (less noise); all three output
    channels are the same.
    """
    gamma = gamma or (BW_GAMMA if mono else FILM_GAMMA)
    a = rgb[..., :3].astype(np.float64)
    full = 65535.0 if rgb.dtype == np.uint16 else (255.0 if rgb.dtype == np.uint8 else max(float(a.max()), 1.0))
    win = film_window(a / full)
    base, n = film_base(a, win, orange=not mono)
    floor = full / 65535.0  # one 16-bit step: keeps log finite
    if mono:
        d = np.log10(base / np.maximum(a, floor)).mean(axis=2, keepdims=True)
        pos = np.repeat(np.power(10.0, d / gamma), 3, axis=2)
    else:
        pos = np.power(base / np.maximum(a, floor), 1.0 / gamma)
    pos[~win] = 0.0
    top = np.percentile(pos[win], 99.9, axis=0) if win.any() else np.ones(3)
    pos = np.clip(pos / np.maximum(top, 1e-12), 0.0, 1.0).astype(np.float32)
    return pos, NegativeResult(base=tuple(float(v) for v in base), base_rows=n)


# Auto-detection (real LS-40, 2026-12-12): on 26 colour negative strip pictures the
# least dense film (the brightest 1% of film pixels, empty gate left out) had B/R
# 0.25-0.40 and G/R 0.48-0.64; on the slides B/R 1.00-1.07, G/R 1.00-1.44. A sunset
# slide is orange overall but its brightest parts are near white, so the brightest
# film is the test, not the average.
DETECT_BR = 0.6
DETECT_GR = 0.75


def looks_negative(rgb: np.ndarray) -> tuple[bool, str]:
    """Whether a linear raw scan is an (uninverted) colour negative, and why."""
    a = rgb[..., :3]
    step = max(1, min(a.shape[0], a.shape[1]) // 700)
    a = a[::step, ::step].astype(np.float64)
    full = float(a.max()) or 1.0
    W = a.shape[1]
    c = a[:, W // 10:W - W // 10]
    med = np.median(c, axis=1)
    uniform = (c.std(axis=1) / np.maximum(med, 1e-9)).max(axis=1) < BASE_UNIFORM
    win = film_window(a / full)
    orange_rows = uniform & (med[:, 2] < BASE_ORANGE * 0.6 * med[:, 0]) & (med[:, 0] > 0.05 * full)
    if orange_rows.sum() * step >= BASE_MIN_ROWS:
        # Clear base is the least dense film on a negative: no picture pixel is clearly
        # brighter. A uniform orange sky on a sunset slide has a brighter sun and highlights.
        pic = win & ~uniform[:, None]
        top = np.percentile(a[pic].sum(axis=1), 99) if pic.sum() > 100 else 0.0
        if np.median(med[orange_rows].sum(axis=1)) >= 0.9 * top:
            return True, f"{orange_rows.sum() * step} rows of orange clear film"
    win[uniform] = False  # empty gate (and clear film) fills whole rows
    px = a[win]
    if len(px) < 100:
        return False, "too little film to tell"
    sm = px.sum(axis=1)
    top = px[sm >= np.percentile(sm, 99)]
    br = float(np.median(top[:, 2] / np.maximum(top[:, 0], 1e-9)))
    gr = float(np.median(top[:, 1] / np.maximum(top[:, 0], 1e-9)))
    neg = br < DETECT_BR and gr < DETECT_GR
    return neg, f"least dense film B/R {br:.2f}, G/R {gr:.2f}"


# Black-and-white negatives (real 2026-12-12). The film's clear gaps and leader are a
# bright plateau right across the frame, with dust specks and base texture (so not
# "uniform"); pixels are neutral once each channel is scaled by the clear film.
CLEAR_FLAT = 0.6     # a clear row's 10th percentile >= this x its 90th percentile (linear data:
                     # real clear margins 0.75-0.80 with the falloff across the film, picture
                     # rows 0.15-0.45; the survey's 0.8 is on gamma-encoded data)
CLEAR_FRAC = 0.9     # ... and >= this x the clearest film's level
MONO_CHROMA = 0.12   # median chroma below this: monochrome (real B&W ~0.03-0.05; colour >= 0.45)
GATE_FRAC = 1.25     # gate vs clear film: real B&W linear raw ~2x (8-bit survey 228 vs 165)


def _plateaus(p10: np.ndarray, flat: np.ndarray) -> list[np.ndarray]:
    """Runs of consecutive flat rows at a steady level (within 10% of the run's median),
    at least 3 rows. Ramps (clear film fading into picture, gate into film) aren't."""
    out = []
    idx = np.flatnonzero(flat)
    if not len(idx):
        return out
    for run in np.split(idx, np.flatnonzero(np.diff(idx) > 1) + 1):
        m = np.median(p10[run])
        steady = run[np.abs(p10[run] - m) <= 0.1 * m]
        if len(steady) >= 3:
            out.append(steady)
    return out


def clear_film_rows(a: np.ndarray, full: float = 65535.0) -> np.ndarray:
    """Rows of clear film right across: the bright plateau (B&W gaps, leader), not gate.

    Real B&W strip pictures (2026-12-12): clear margins are plateaus of steady brightness,
    with ramps into the picture; flat dense picture areas are plateaus far darker; empty
    gate, where present, is a plateau about 2x brighter than clear film.
    """
    W = a.shape[1]
    c = a[:, W // 10:W - W // 10].mean(axis=2)
    p10, p90 = np.percentile(c, 10, axis=1), np.percentile(c, 90, axis=1)
    flat = p10 >= CLEAR_FLAT * np.maximum(p90, 1e-9)
    plats = _plateaus(p10, flat)
    if not plats:
        return np.array([], int)
    levels = np.array([np.median(p10[r]) for r in plats])
    # A plateau at the clipping limit is gate: exposed for the film, the gate clips, and
    # then it is only ~1.4x the clear film instead of ~2x (real 2026-12-12)
    ok = levels < 0.97 * full
    if not ok.any():
        return np.array([], int)
    plats, levels = [r for r, k in zip(plats, ok) if k], levels[ok]
    # Clear film is at the ends of the frame (gaps and leader along the strip) and stops at
    # a sharp frame edge: within 3% of the height inwards the film is far denser (real:
    # clear ~40,000, picture 2,000-8,000 0.35 mm on). A bright, even band of sky on a
    # black-and-white slide is neither.
    n = len(p10)
    reach = max(2, int(0.03 * n))
    edge = []
    for r, v in zip(plats, levels):
        at_start, at_end = r.min() < 0.2 * n, r.max() > 0.8 * n
        inner = r.max() + reach if at_start else r.min() - reach
        sharp = 0 <= inner < n and p10[inner] <= 0.6 * v
        # and it is the outermost film: towards the frame's end there is only flat film
        # (clear, gate, adapter) or gate in part of the row, no picture
        outer = np.arange(0, r.min()) if at_start else np.arange(r.max() + 1, n)
        bare = flat[outer] | (p90[outer] >= min(GATE_FRAC * v, 0.97 * full))
        outermost = len(outer) == 0 or (~bare).sum() <= max(1, 0.02 * n)
        edge.append((at_start or at_end) and outermost and (sharp or v >= 0.97 * full))
    edge = np.array(edge)
    if not edge.any():
        return np.array([], int)
    plats, levels = [r for r, k in zip(plats, edge) if k], levels[edge]
    top = levels.max()
    bright = levels >= 0.4 * top  # flat dense picture areas are far darker
    # gate: a bright plateau at least GATE_FRAC^2 above another bright one
    lower = levels[bright & (levels < top / GATE_FRAC ** 2)]
    if len(lower):
        bright &= levels < top / GATE_FRAC ** 2
    level = levels[bright].max()
    keep = [r for r, v, b in zip(plats, levels, bright) if b and v >= CLEAR_FRAC * level]
    return np.sort(np.concatenate(keep))


def chroma(a: np.ndarray, ref: np.ndarray) -> float:
    """Median colourfulness of film pixels after scaling each channel by `ref`."""
    n = a / np.maximum(ref, 1e-9)
    m = n.mean(axis=2)
    ok = (m > 0.02 * m.max()) & (m < 2.0)
    if ok.sum() < 100:
        return -1.0
    return float(np.median((n.std(axis=2) / np.maximum(m, 1e-9))[ok]))


def film_type(rgb: np.ndarray) -> tuple[str, str]:
    """"colour", "bw" (negatives) or "positive" for a linear raw scan, and why."""
    neg, why = looks_negative(rgb)
    if neg:
        return "colour", why
    a = rgb[..., :3]
    step = max(1, min(a.shape[0], a.shape[1]) // 700)
    a = a[::step, ::step].astype(np.float64)
    rows = clear_film_rows(a)
    if len(rows) * step < BASE_MIN_ROWS:
        return "positive", why
    W = a.shape[1]
    base = np.median(np.median(a[rows, W // 10:W - W // 10], axis=1), axis=0)
    win = film_window(a / max(float(a.max()), 1.0))
    # Clear base is the least dense film: nothing in the picture is clearly brighter (a flat
    # band of sunset sky on a slide has a brighter sun). Gate rows are left out.
    c = a[:, W // 10:W - W // 10].sum(axis=2)
    p10, p90 = np.percentile(c, 10, axis=1), np.percentile(c, 90, axis=1)
    # gate in any part of the row (the strip's end isn't straight); gate that clipped counts too
    gate = p90 >= min(GATE_FRAC * base.sum(), 0.97 * 3 * 65535.0)
    pic = win.copy()
    pic[rows] = False
    pic[gate] = False
    lum = a[pic].sum(axis=1)
    clear_top = np.percentile(a[rows][:, W // 10:W - W // 10].sum(axis=2), 99)  # same lamp falloff
    if len(lum) > 100 and np.percentile(lum, 99) > 1.1 * clear_top:
        return "positive", why
    c = chroma(a[win][None], base)
    if 0 <= c < MONO_CHROMA:
        return "bw", f"{len(rows) * step} rows of clear film, neutral picture (chroma {c:.3f})"
    return "positive", why
