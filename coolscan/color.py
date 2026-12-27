"""Automatic colour correction and fade restoration for slide scans.

Input is the scanner's linear 16-bit RGB (ideally after dust removal). The
output is a 16-bit sRGB-encoded image ready for viewing and editing.

Old slides fade unevenly: each dye layer loses density at its own rate, so
a faded slide has a colour cast that differs between shadows, midtones and
highlights. Fixing that takes three per-channel adjustments:

1. Black and white points. Each channel is stretched so the darkest and
   brightest picture content (robust percentiles over the film area, mount
   excluded) reach black and white. This removes casts in the extremes and
   restores contrast lost to fading.
2. Midtone balance. A per-channel gamma removes the cast that remains in the
   midtones. It starts from a grey-world estimate (mean log level equal in
   all channels) and is then refined on the most nearly neutral pixels, so a
   scene that is legitimately dominated by one colour isn't pushed to grey.
3. Optional saturation boost (faded dyes also lose saturation), then sRGB
   encoding.

This is the same idea as the "restore faded colour" tools in scanner software
(for example Nikon's Digital ROC); it isn't a copy of any of them.
"""

from __future__ import annotations

from dataclasses import dataclass, field

import numpy as np

from .dust import erode, film_area


@dataclass
class ColorParams:
    """Tuning of the colour correction."""
    black_pct: float = 0.1      # percentile used as each channel's black point
    white_pct: float = 99.9     # percentile used as each channel's white point
    strength: float = 1.0       # 0 = levels only, 1 = full midtone balance
    saturation: float = 1.0     # 1 = unchanged
    neutral_frac: float = 0.25  # fraction of most-neutral pixels used to refine the balance
    max_gamma: float = 2.0      # per-channel midtone gamma is limited to [1/max_gamma, max_gamma]


@dataclass
class ColorResult:
    """What analyse() found: per-channel black and white points (input scale) and midtone gammas."""
    black: list = field(default_factory=list)
    white: list = field(default_factory=list)
    gamma: list = field(default_factory=list)

    def describe(self) -> str:
        # raw scans are 0-65535; a converted negative is 0-1
        f = lambda v: ", ".join((f"{x:.0f}" if max(self.white) > 2 else f"{x:.4f}") for x in v)
        g = ", ".join(f"{x:.2f}" for x in self.gamma)
        return f"black ({f(self.black)}), white ({f(self.white)}), midtone gamma ({g})"


def srgb_encode(lin: np.ndarray) -> np.ndarray:
    """Linear [0,1] -> sRGB-encoded [0,1]."""
    lin = np.clip(lin, 0.0, 1.0)
    return np.where(lin <= 0.0031308, lin * 12.92, 1.055 * np.power(lin, 1 / 2.4) - 0.055)


def picture_area(rgb: np.ndarray, ir: np.ndarray | None = None, margin_frac: float = 0.015) -> np.ndarray:
    """Pixels to take statistics from: inside the film window, away from the mount edge."""
    if ir is not None:
        film = film_area(ir)   # dyes are IR-transparent, so only the mount is dark here
    else:
        film = film_window(rgb)
    margin = max(4, int(min(rgb.shape[:2]) * margin_frac))
    inner = erode(film, margin)
    return inner if inner.sum() > 1000 else film


def _longest_run(flags: np.ndarray) -> tuple[int, int]:
    """[start, end) of the longest run of True; the whole range if there is none."""
    best, start, cur = (0, len(flags)), None, 0
    blen = -1
    for i, f in enumerate(np.r_[flags, False]):
        if f and start is None:
            start = i
        elif not f and start is not None:
            if i - start > blen:
                blen, best = i - start, (start, i)
            start = None
    return best


def film_window(rgb: np.ndarray, level: float = 0.03) -> np.ndarray:
    """Film window from RGB alone: the rectangle of rows/columns that aren't uniformly dark.

    Brightness per pixel can't tell a slide mount from a large dark area of the
    picture (both are nearly opaque), but a mount row or column is dark all the
    way across, while one through the picture almost always has brighter parts.
    """
    lum = rgb[::2, ::2].astype(np.float32).max(axis=2)
    thr = level * float(np.percentile(lum, 99.5))
    rows = np.percentile(lum, 90, axis=1) > thr
    cols = np.percentile(lum, 90, axis=0) > thr
    r0, r1 = _longest_run(rows)
    c0, c1 = _longest_run(cols)
    m = np.zeros(rgb.shape[:2], bool)
    m[r0 * 2:r1 * 2, c0 * 2:c1 * 2] = True
    return m


def _sample(mask: np.ndarray, max_n: int = 400_000) -> tuple[np.ndarray, np.ndarray]:
    """Coordinates (ys, xs) of the mask's pixels, thinned evenly to at most max_n (speed)."""
    ys, xs = np.nonzero(mask)
    if len(ys) > max_n:
        step = len(ys) // max_n + 1
        ys, xs = ys[::step], xs[::step]
    return ys, xs


def analyse(rgb: np.ndarray, area: np.ndarray, p: ColorParams) -> ColorResult:
    """Work out black/white points and midtone gammas from the picture area."""
    ys, xs = _sample(area)
    px = rgb[ys, xs, :3].astype(np.float64)
    res = ColorResult()
    for c in range(3):
        lo, hi = np.percentile(px[:, c], [p.black_pct, p.white_pct])
        if hi - lo < 1e-6 * max(hi, 1.0):
            hi = lo + 1.0
        res.black.append(float(lo))
        res.white.append(float(hi))

    lev = (px - np.array(res.black)) / (np.array(res.white) - np.array(res.black))
    ok = np.all((lev > 0.01) & (lev < 0.99), axis=1)
    if ok.sum() < 100 or p.strength <= 0:
        res.gamma = [1.0, 1.0, 1.0]
        return res
    L = np.log(lev[ok])                       # negative numbers; 0 = white

    # grey world in log space: equal mean log level in every channel
    means = L.mean(axis=0)
    target = means.mean()
    g = target / means

    # refine on the most neutral pixels (smallest spread between channels after balancing)
    for _ in range(3):
        B = L * g
        spread = B.std(axis=1)
        sel = spread <= np.quantile(spread, p.neutral_frac)
        if sel.sum() < 50:
            break
        Ls = L[sel]
        t = (Ls * g).mean(axis=1, keepdims=True)  # each pixel's neutral level
        g = (Ls * t).sum(axis=0) / np.maximum((Ls * Ls).sum(axis=0), 1e-12)
        g *= target / (means * g).mean()          # keep overall brightness

    g = 1.0 + p.strength * (g - 1.0)
    g = np.clip(g, 1.0 / p.max_gamma, p.max_gamma)
    res.gamma = [float(x) for x in g]
    return res


def apply(rgb: np.ndarray, res: ColorResult, p: ColorParams) -> np.ndarray:
    """Apply a ColorResult to a linear RGB image -> 16-bit sRGB-encoded image."""
    out = np.empty(rgb.shape[:2] + (3,), np.float32)
    for c in range(3):
        v = (rgb[..., c].astype(np.float32) - res.black[c]) / (res.white[c] - res.black[c])
        out[..., c] = np.power(np.clip(v, 0.0, 1.0), res.gamma[c])
    if p.saturation != 1.0:
        y = 0.2126 * out[..., 0] + 0.7152 * out[..., 1] + 0.0722 * out[..., 2]
        out = y[..., None] + p.saturation * (out - y[..., None])
    enc = srgb_encode(out)
    return np.rint(enc * 65535.0).astype(np.uint16)


def correct_color(rgb: np.ndarray, ir: np.ndarray | None = None, params: ColorParams | None = None):
    """Analyse and correct a linear slide scan. Returns (16-bit sRGB image, ColorResult)."""
    p = params or ColorParams()
    area = picture_area(rgb, ir)
    res = analyse(rgb, area, p)
    return apply(rgb, res, p), res


def srgb_icc_profile() -> bytes | None:
    """An sRGB ICC profile to embed in output TIFFs, so viewers know how to show them."""
    try:
        from PIL import ImageCms

        return ImageCms.ImageCmsProfile(ImageCms.createProfile("sRGB")).tobytes()
    except Exception:  # pragma: no cover - littlecms not available
        return None
