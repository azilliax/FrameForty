# SPDX-License-Identifier: GPL-2.0-only
"""Dust and scratch removal without infrared, for black-and-white (silver) negatives.

Silver blocks infrared just as it blocks light, so on B&W film the IR channel shows the
picture and `dust.py` can't be used. Here marks are found in the scan itself (the linear,
uninverted negative), where dust and scratches block light: dark marks that become white
specks and lines in the positive.

Dust is no denser than the dense parts of the picture (real 2026-12-12: dust D 1.47 against
picture highlights up to 2.2), so brightness can't separate them. Shape and surroundings can:

* Specks: small (at most `speck_len` px across), far above the grain at their own scale
  (real dust 10-20 sigma), on smooth film. A bright detail of the picture sits among other
  picture structure (railings, window frames), so the film around it isn't smooth.
* Scratches: thin straight ridges, found by averaging the contrast along short line segments
  at `angles` orientations (grain averages out, a scratch doesn't) and requiring the line to
  be denser than the film on *both* sides (a picture edge is dense on one side only). As with
  specks, they're only taken where the film around them is smooth, so thin bright picture
  lines (spokes, chrome, frames) are left alone. A scratch running through busy picture
  stays: missing a mark costs less than erasing a detail.

Marks are filled from their surroundings with `dust.inpaint`.
"""
from __future__ import annotations

import time
from dataclasses import dataclass

import numpy as np

from . import dust as _d


@dataclass
class MarkParams:
    """Tuning of the mark detection. Specks are found at full size, scratches on a half-size image."""
    background: int = 5         # px: the local mean a speck is compared with
    seed_sigma: float = 8.0     # a speck must exceed this many grain sigmas somewhere ...
    grow_sigma: float = 3.0     # ... and includes its pixels above this
    speck_len: int = 30         # px: larger marks aren't specks (scratches are found separately)
    smooth: float = 3.2         # film around a mark: local spread / grain spread at most this
    texture_radius: int = 8     # px
    line_half: int = 15         # half-resolution px: half the length of the line segments (~0.5 mm)
    line_side: int = 2          # half-resolution px: the film each side of a line is this far out
    angles: int = 16            # line orientations tried, evenly over 180 degrees
    line_sigma: float = 6.0     # line response over its own noise
    line_len: int = 15          # half-resolution px: the shortest scratch
    line_smooth: float = 2.0    # as `smooth`, for scratches (grain spread of the half-size image)
    line_crowd: float = 1.6     # line pixels within `crowd_radius`, per row of the box, over the
    crowd_radius: int = 8       # line's own width: more is parallel picture structure (railings)
    line_width: float = 4.0     # half-resolution px: wider isn't a scratch
    grow_px: int = 1            # px: extra dilation of the final mask
    noise_block: int = 128      # px: block size of the local noise estimate

    @classmethod
    def for_sensitivity(cls, sensitivity: float = 1.0) -> "MarkParams":
        """2.0 halves the detection thresholds (fainter marks, more risk to picture detail)."""
        if sensitivity <= 0:
            raise ValueError("sensitivity must be positive")
        p = cls()
        k = 1.0 / sensitivity
        p.seed_sigma = max(4.0, p.seed_sigma * k)
        p.line_sigma = max(3.0, p.line_sigma * k)
        return p


@dataclass
class MarkResult:
    """What detect_marks() found and how long it (and the fill) took."""
    mask: np.ndarray            # bool, pixels that were filled
    specks: int
    scratches: int
    seconds: float = 0.0

    @property
    def fraction(self) -> float:
        """Share of the picture that was filled (0..1)."""
        return float(self.mask.mean()) if self.mask.size else 0.0

    def describe(self) -> str:
        return (f"{self.specks} specks and {self.scratches} scratches, "
                f"{self.fraction * 100:.2f}% of the picture")


# ---------------------------------------------------------------- helpers

def label(mask: np.ndarray) -> tuple[np.ndarray, int]:
    """8-connected components: (labels, n), 0 = background. NumPy only (no SciPy here)."""
    H, W = mask.shape
    lab = np.zeros((H, W), np.int32)
    m = mask.astype(np.int8)
    edge = np.diff(np.pad(m, ((0, 0), (1, 1))), axis=1)
    rs, cs = np.nonzero(edge == 1)
    _, ce = np.nonzero(edge == -1)                  # runs [cs, ce) in row-major order
    n = len(rs)
    if n == 0:
        return lab, 0
    parent = np.arange(n)

    def find(i):
        while parent[i] != i:
            parent[i] = parent[parent[i]]
            i = parent[i]
        return i

    first = np.searchsorted(rs, np.arange(H + 1))
    for r in range(1, H):
        i, a1 = first[r - 1], first[r]
        j, b1 = first[r], first[r + 1]
        while i < a1 and j < b1:
            if cs[i] <= ce[j] and cs[j] <= ce[i]:   # overlapping or diagonal neighbours
                x, y = find(i), find(j)
                if x != y:
                    parent[max(x, y)] = min(x, y)
            if ce[i] < ce[j]:
                i += 1
            else:
                j += 1
    roots = np.fromiter((find(i) for i in range(n)), int, n)
    _, comp = np.unique(roots, return_inverse=True)
    for k in range(n):
        lab[rs[k], cs[k]:ce[k]] = comp[k] + 1
    return lab, int(comp.max()) + 1


def _components(lab: np.ndarray, n: int, value: np.ndarray):
    """Per component: size across (bounding-box diagonal) and the mean of `value`."""
    ys, xs = np.nonzero(lab)
    l = lab[ys, xs]
    area = np.bincount(l, minlength=n + 1).astype(float)
    y0 = np.full(n + 1, 1 << 30)
    np.minimum.at(y0, l, ys)
    y1 = np.zeros(n + 1, int)
    np.maximum.at(y1, l, ys)
    x0 = np.full(n + 1, 1 << 30)
    np.minimum.at(x0, l, xs)
    x1 = np.zeros(n + 1, int)
    np.maximum.at(x1, l, xs)
    size = np.hypot(y1 - y0 + 1, x1 - x0 + 1)
    mean = np.bincount(l, weights=value[ys, xs], minlength=n + 1) / np.maximum(area, 1)
    return size, mean


def _mad(v: np.ndarray) -> float:
    """Robust standard deviation: the median absolute deviation / 0.674."""
    return float(np.median(np.abs(v - np.median(v)))) / 0.674


def _local_sd(a: np.ndarray, exclude: np.ndarray, r: int) -> np.ndarray:
    """Standard deviation of `a` over a (2r+1)^2 square, leaving out the `exclude` pixels."""
    w = (~exclude).astype(np.float32)
    s0 = np.maximum(_d.box_sum(w, r), 1)
    mu = _d.box_sum(a * w, r) / s0
    return np.sqrt(np.maximum(_d.box_sum(a * a * w, r) / s0 - mu * mu, 0))


def _shift(a: np.ndarray, dy: float, dx: float) -> np.ndarray:
    """a moved by (dy, dx) whole pixels, edges repeated (no wrap-around)."""
    dy, dx = int(round(dy)), int(round(dx))
    H, W = a.shape
    p = max(abs(dy), abs(dx))
    if p == 0:
        return a
    b = np.pad(a, p, mode="edge")
    return b[p - dy:p - dy + H, p - dx:p - dx + W]


# ---------------------------------------------------------------- detection

def detect_specks(density: np.ndarray, p: MarkParams) -> tuple[np.ndarray, int]:
    """Small dense marks on smooth film. `density` = -log(transmission)."""
    ones = np.ones(density.shape, bool)

    def contrast(exclude):
        w = (~exclude).astype(np.float32)
        bg = _d.box_sum(density * w, p.background) / np.maximum(_d.box_sum(w, p.background), 1)
        return density - bg

    c = contrast(np.zeros(density.shape, bool))
    noise = np.maximum(_d._block_stat_map(c, ones, p.noise_block, _mad, 0.02), 1e-4)
    # again with the marks left out of their own background
    c = contrast(_d.dilate(c > 3 * noise, 2))
    noise = np.maximum(_d._block_stat_map(c, ones, p.noise_block, _mad, 0.02), 1e-4)
    cand = _d.reconstruct(c > p.seed_sigma * noise, c > p.grow_sigma * noise, max_iter=2 * p.speck_len)
    lab, n = label(cand)
    if n == 0:
        return cand, 0
    tex = _local_sd(density, _d.dilate(cand, 2), p.texture_radius) / noise
    size, texm = _components(lab, n, tex)
    ok = (size <= p.speck_len) & (texm <= p.smooth)
    ok[0] = False
    return ok[lab], int(ok.sum())


def detect_scratches(density: np.ndarray, p: MarkParams) -> tuple[np.ndarray, int]:
    """Thin straight dense ridges on smooth film, found on a half-size image."""
    H, W = density.shape
    h, w = H // 2, W // 2
    if h < 4 or w < 4:
        return np.zeros((H, W), bool), 0
    d2 = density[:2 * h, :2 * w].reshape(h, 2, w, 2).mean(axis=(1, 3))
    best = np.full(d2.shape, -np.inf, np.float32)
    for a in np.arange(p.angles) * np.pi / p.angles:
        ty, tx = np.sin(a), np.cos(a)
        acc = np.zeros_like(d2)
        for s in range(-p.line_half, p.line_half + 1):
            acc += _shift(d2, s * ty, s * tx)
        acc /= 2 * p.line_half + 1
        ny, nx = tx * p.line_side, -ty * p.line_side
        ridge = np.minimum(acc - _shift(acc, ny, nx), acc - _shift(acc, -ny, -nx))
        best = np.maximum(best, ridge)
    ones = np.ones(d2.shape, bool)
    z = (best - np.median(best)) / np.maximum(_d._block_stat_map(best, ones, p.noise_block // 2, _mad, 0.01), 1e-5)
    line = z > p.line_sigma
    lab, n = label(line)
    if n == 0:
        return np.zeros((H, W), bool), 0
    grain = np.maximum(_d._block_stat_map(d2 - _d.box_mean(d2, 1), ones, p.noise_block // 2, _mad, 0.01), 1e-5)
    tex = _local_sd(d2, _d.dilate(line, 1), p.texture_radius - 2) / grain
    size, texm = _components(lab, n, tex)
    # Other lines close by: each line is left out of the texture measure, so a railing's
    # bars would make each other look like scratches on smooth film.
    crowd = _d.box_sum(line.astype(np.float32), p.crowd_radius) / (2 * p.crowd_radius + 1)
    _, crowdm = _components(lab, n, crowd)
    area = np.bincount(lab.ravel(), minlength=n + 1)
    width = np.maximum(area / np.maximum(size, 1), 1.0)
    ok = ((size >= p.line_len) & (width <= p.line_width) & (texm <= p.line_smooth)
          & (crowdm <= p.line_crowd * width))
    ok[0] = False
    small = ok[lab]
    full = np.zeros((H, W), bool)
    full[:2 * h, :2 * w] = small.repeat(2, 0).repeat(2, 1)
    return full, int(ok.sum())


def detect_marks(img: np.ndarray, params: MarkParams | None = None,
                 area: np.ndarray | None = None) -> MarkResult:
    """Find dust and scratches in a linear B&W negative scan (H x W or H x W x C)."""
    p = params or MarkParams()
    t0 = time.time()
    t = img.astype(np.float32)
    if t.ndim == 3:
        t = t.mean(axis=2)
    density = -np.log(np.maximum(t, 1.0))
    specks, ns = detect_specks(density, p)
    # Specks out first: a speck answers the line filter at every angle and would come back
    # as a short fat "scratch" around it.
    if ns:
        sm = _d.dilate(specks, 2)
        w = (~sm).astype(np.float32)
        bg = _d.box_sum(density * w, 8) / np.maximum(_d.box_sum(w, 8), 1)
        density = np.where(sm, bg, density)
    scratches, nl = detect_scratches(density, p)
    mask = _d.dilate(specks | scratches, p.grow_px)
    if area is not None:
        mask &= area
    return MarkResult(mask=mask, specks=ns, scratches=nl, seconds=time.time() - t0)


def remove_marks(img: np.ndarray, params: MarkParams | None = None,
                 area: np.ndarray | None = None) -> tuple[np.ndarray, MarkResult]:
    """Detect and fill dust and scratches in a linear B&W negative. Returns (cleaned, result)."""
    res = detect_marks(img, params, area)
    if not res.mask.any():
        return img, res
    t0 = time.time()
    out = _d.inpaint(img, res.mask, smooth_iter=10)
    res.seconds += time.time() - t0
    return out, res
