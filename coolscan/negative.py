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
BASE_UNIFORM = 0.08    # clear film rows: spread / level below this (real: 0.03-0.06)
BASE_ORANGE = 0.8      # ... and blue below this fraction of red (real base: 0.28; gate: >1)
BASE_MIN_ROWS = 10


@dataclass
class NegativeResult:
    base: tuple          # film base per channel (raw scale)
    base_rows: int       # clear-film rows it was measured on (0: percentile fallback)

    def describe(self) -> str:
        b = ", ".join(f"{v:.0f}" for v in self.base)
        how = f"{self.base_rows} clear-film rows" if self.base_rows else "brightest film (no clear rows)"
        return f"film base ({b}) from {how}"


def film_base(rgb: np.ndarray, window: np.ndarray | None = None) -> tuple[np.ndarray, int]:
    """The orange mask's colour (raw scale) and the number of clear rows it came from."""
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


def invert(rgb: np.ndarray, gamma: float = FILM_GAMMA) -> tuple[np.ndarray, NegativeResult]:
    """Linear positive (float32, 0 outside the film window) from a linear negative scan."""
    a = rgb[..., :3].astype(np.float64)
    full = 65535.0 if rgb.dtype == np.uint16 else (255.0 if rgb.dtype == np.uint8 else max(float(a.max()), 1.0))
    win = film_window(a / full)
    base, n = film_base(a, win)
    floor = full / 65535.0  # one 16-bit step: keeps log finite
    pos = np.power(base / np.maximum(a, floor), 1.0 / gamma)
    pos[~win] = 0.0
    top = np.percentile(pos[win], 99.9, axis=0) if win.any() else np.ones(3)
    pos = np.clip(pos / np.maximum(top, 1e-12), 0.0, 1.0).astype(np.float32)
    return pos, NegativeResult(base=tuple(float(v) for v in base), base_rows=n)
