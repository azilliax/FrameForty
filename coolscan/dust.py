"""Infrared dust and scratch removal (an ICE-like process).

Film dyes are almost transparent to infrared, so the IR channel shows mainly
what blocks light physically: dust, hairs, fibres and scratches. They show up
as small, sharp, dark marks on a bright, fairly even background.

The IR channel also carries a faint "ghost" of the picture (some dyes absorb a
little IR) and an embossed look along picture edges. Those features are broad
or shallow, while dust is small and deep. So we don't model IR from RGB.
Instead we compare each pixel with the local *upper envelope* of the IR (a
morphological closing, which erases dark features narrower than the window)
and threshold the depth below it, in log units, against the local noise.

Detection uses hysteresis: a mark must contain at least one clearly dark
"seed" pixel, and then grows into connected, moderately dark pixels. Grain
noise rarely reaches the seed level, so isolated grain isn't flagged.

Flagged pixels are then filled from their unflagged surroundings
(normalised convolution at growing radii, then a few smoothing passes).

Only NumPy and Pillow are used.
"""

from __future__ import annotations

from dataclasses import dataclass

import numpy as np
from PIL import Image


# ---------------------------------------------------------------- filters

def _running_max_lastaxis(a: np.ndarray, r: int) -> np.ndarray:
    """Max over a window of 2r+1 along the last axis (van Herk / Gil-Werman, O(1) per pixel)."""
    if r <= 0:
        return a.copy()
    w = 2 * r + 1
    n = a.shape[-1]
    lead = a.shape[:-1]
    fill = a.min()
    # pad r on the left (window centred), then up to a multiple of w
    total = n + 2 * r
    nb = -(-total // w)
    pad_right = nb * w - n - r
    p = np.concatenate(
        [np.full(lead + (r,), fill, a.dtype), a, np.full(lead + (pad_right,), fill, a.dtype)], axis=-1
    )
    blocks = p.reshape(lead + (nb, w))
    g = np.maximum.accumulate(blocks, axis=-1).reshape(lead + (nb * w,))
    h = np.maximum.accumulate(blocks[..., ::-1], axis=-1)[..., ::-1].reshape(lead + (nb * w,))
    # window [i, i+w-1] in padded coordinates -> max(h[i], g[i+w-1])
    out = np.maximum(h[..., :n], g[..., w - 1 : w - 1 + n])
    return out


def max_filter(a: np.ndarray, r: int) -> np.ndarray:
    """Square (2r+1)^2 maximum filter."""
    out = _running_max_lastaxis(a, r)
    return _running_max_lastaxis(out.swapaxes(-1, -2), r).swapaxes(-1, -2).copy()


def min_filter(a: np.ndarray, r: int) -> np.ndarray:
    """Square (2r+1)^2 minimum filter."""
    return -max_filter(-a, r)


def box_mean(a: np.ndarray, r: int) -> np.ndarray:
    """Mean over a (2r+1)^2 square, edges handled by reflecting the image."""
    if r <= 0:
        return a.astype(np.float32)
    k = 2 * r + 1
    p = np.pad(a.astype(np.float64), r, mode="reflect")
    c = np.zeros((p.shape[0] + 1, p.shape[1] + 1))
    c[1:, 1:] = p.cumsum(0).cumsum(1)
    s = c[k:, k:] - c[:-k, k:] - c[k:, :-k] + c[:-k, :-k]
    return (s / (k * k)).astype(np.float32)


def box_sum(a: np.ndarray, r: int) -> np.ndarray:
    """Sum over a (2r+1)^2 square (float32), edges reflected."""
    return box_mean(a, r) * float((2 * r + 1) ** 2)


def dilate(mask: np.ndarray, r: int) -> np.ndarray:
    """Grow a boolean mask by r px (square)."""
    if r <= 0:
        return mask.copy()
    return max_filter(mask.view(np.uint8), r).astype(bool)


def erode(mask: np.ndarray, r: int) -> np.ndarray:
    """Shrink a boolean mask by r px (square)."""
    return ~dilate(~mask, r)


def _block_stat_map(a: np.ndarray, valid: np.ndarray, block: int, fn, default: float) -> np.ndarray:
    """Apply fn (on valid pixels) per block, then interpolate back to full size."""
    H, W = a.shape
    nby, nbx = -(-H // block), -(-W // block)
    grid = np.full((nby, nbx), np.nan, np.float32)
    for by in range(nby):
        ys = slice(by * block, min(H, (by + 1) * block))
        for bx in range(nbx):
            xs = slice(bx * block, min(W, (bx + 1) * block))
            v = a[ys, xs][valid[ys, xs]]
            if v.size >= block * block // 8:
                grid[by, bx] = fn(v)
    if np.all(np.isnan(grid)):
        grid[:] = default
    # fill empty blocks with the nearest-ish value (global median), then resize bilinear
    grid = np.where(np.isnan(grid), np.nanmedian(grid), grid).astype(np.float32)
    img = Image.fromarray(grid).resize((W, H), Image.BILINEAR)
    return np.asarray(img, dtype=np.float32)


def reconstruct(seeds: np.ndarray, allowed: np.ndarray, max_iter: int = 400) -> np.ndarray:
    """Grow seeds inside `allowed` (8-connected) until stable: morphological reconstruction."""
    cur = seeds & allowed
    for _ in range(max_iter):
        nxt = dilate(cur, 1) & allowed
        if np.array_equal(nxt, cur):
            break
        cur = nxt
    return cur


# ---------------------------------------------------------------- detection

@dataclass
class DustParams:
    """Tuning of the infrared dust detection; depths and noise are in natural-log units."""
    window: int = 20          # closing radius in px: marks narrower than 2*window+1 are found
    seed_sigma: float = 7.0   # seed: depth > seed_sigma * local noise ...
    seed_min: float = 0.25    # ... and > this many log units (0.25 = IR cut by ~22%)
    grow_sigma: float = 3.0   # grow into pixels with depth > grow_sigma * noise ...
    grow_min: float = 0.07    # ... and > this
    grow_px: int = 2          # extra dilation of the final mask (soft edges, RGB/IR blur difference)
    film_level: float = 0.25  # IR below this fraction of its 75th percentile counts as mount/frame
    edge_margin: int = 0      # px to ignore inside the film edge (0 = window)
    noise_block: int = 128    # px: block size of the local noise estimate

    @classmethod
    def for_sensitivity(cls, sensitivity: float = 1.0) -> "DustParams":
        """Scale the detection thresholds: 2.0 halves them (catches fainter dust), 0.5 doubles them."""
        if sensitivity <= 0:
            raise ValueError("sensitivity must be positive")
        p = cls()
        k = 1.0 / sensitivity
        p.seed_sigma *= k
        p.seed_min *= k
        p.grow_sigma *= k
        p.grow_min *= k
        return p


@dataclass
class DustResult:
    """What detect_dust() found."""
    mask: np.ndarray          # bool, pixels that were corrected
    depth: np.ndarray         # float32, log depth below the local IR envelope
    film: np.ndarray          # bool, film area (outside the mount)
    noise: np.ndarray         # float32, local noise estimate (log units)

    @property
    def fraction(self) -> float:
        """Share of the film area that was corrected (0..1)."""
        f = self.film.sum()
        return float(self.mask.sum() / f) if f else 0.0


def film_area(ir: np.ndarray, level: float = 0.25) -> np.ndarray:
    """Pixels inside the slide window: IR well above the dark mount."""
    irf = ir.astype(np.float32)
    bright = irf > np.percentile(irf, 75) * level
    # Small dark specks inside the film must stay "film": close holes up to ~60 px.
    # Pad with "not film" first so a narrow mount strip at the image edge isn't filled in.
    r = 30
    pad = 2 * r + 1
    closed = erode(dilate(np.pad(bright, pad, constant_values=False), r), r)
    return closed[pad:-pad, pad:-pad]


def detect_dust(ir: np.ndarray, params: DustParams | None = None) -> DustResult:
    """Find dust and scratches in an IR channel (any integer or float dtype, linear)."""
    p = params or DustParams()
    irf = ir.astype(np.float32)
    film = film_area(irf, p.film_level)
    med = float(np.median(irf[film])) if film.any() else float(np.median(irf))
    logir = np.log(np.maximum(irf, med * 1e-3))

    # Outside the film, use the film median so the mount edge doesn't look like a deep mark.
    lf = np.where(film, logir, np.log(med)).astype(np.float32)
    env = min_filter(max_filter(lf, p.window), p.window)        # closing = upper envelope
    env = np.maximum(box_mean(env, max(1, p.window // 4)), lf)  # soften the blocky closing
    depth = (env - lf).astype(np.float32)

    margin = p.edge_margin or p.window
    inner = erode(film, margin)

    # Local noise: depth of ordinary pixels is a one-sided noise distribution;
    # its median scales with the noise sigma (median of |N(0,s)| = 0.674 s).
    noise = _block_stat_map(depth, inner & (depth < 0.3), p.noise_block,
                            lambda v: float(np.median(v)) / 0.674, 0.02)
    noise = np.maximum(noise, 0.005)

    seeds = inner & (depth > np.maximum(p.seed_min, p.seed_sigma * noise))
    weak = inner & (depth > np.maximum(p.grow_min, p.grow_sigma * noise))
    mask = reconstruct(seeds, weak)
    mask = dilate(mask, p.grow_px) & film
    return DustResult(mask=mask, depth=depth, film=film, noise=noise)


# ---------------------------------------------------------------- inpainting

def inpaint(img: np.ndarray, mask: np.ndarray, valid: np.ndarray | None = None,
            smooth_iter: int = 30) -> np.ndarray:
    """Fill masked pixels of a 2-D or HxWxC image from nearby unmasked, valid pixels."""
    if img.ndim == 3:
        return np.stack([inpaint(img[..., c], mask, valid, smooth_iter) for c in range(img.shape[2])], axis=-1)
    dtype = img.dtype
    out = img.astype(np.float32)
    known = ~mask if valid is None else (~mask & valid)
    todo = mask.copy()

    # Work on the bounding box of the mask (plus room) only where possible: keep it simple, whole image.
    r = 2
    while todo.any() and r <= 256:
        num = box_sum(out * known, r)
        den = box_sum(known.astype(np.float32), r)
        ok = todo & (den > 0.5)
        out[ok] = num[ok] / den[ok]
        todo &= ~ok
        r *= 2

    # Smooth the filled area so it blends with its border (Laplace relaxation).
    if smooth_iter > 0 and mask.any():
        ys, xs = np.nonzero(mask)
        y0, y1 = max(0, ys.min() - 2), min(mask.shape[0], ys.max() + 3)
        x0, x1 = max(0, xs.min() - 2), min(mask.shape[1], xs.max() + 3)
        sub = out[y0:y1, x0:x1]
        m = mask[y0:y1, x0:x1]
        for _ in range(smooth_iter):
            avg = (np.roll(sub, 1, 0) + np.roll(sub, -1, 0) + np.roll(sub, 1, 1) + np.roll(sub, -1, 1)) * 0.25
            sub[m] = avg[m]
        out[y0:y1, x0:x1] = sub

    if np.issubdtype(dtype, np.integer):
        info = np.iinfo(dtype)
        out = np.clip(np.rint(out), info.min, info.max)
    return out.astype(dtype)


def remove_dust(rgb: np.ndarray, ir: np.ndarray, params: DustParams | None = None):
    """Detect dust in `ir` and inpaint it in `rgb`. Returns (cleaned rgb, DustResult)."""
    if rgb.shape[:2] != ir.shape[:2]:
        raise ValueError(f"RGB {rgb.shape[:2]} and IR {ir.shape[:2]} sizes differ")
    res = detect_dust(ir, params)
    cleaned = inpaint(rgb, res.mask, valid=res.film)
    return cleaned, res
