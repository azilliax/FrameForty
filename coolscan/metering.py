"""Highlight-based exposure metering done by the app (not the scanner).

The CCD response is linear in exposure time, so one quick low-resolution
scan at reduced exposure tells us how far the brightest part of the frame is
from clipping, and the exposure can be scaled to put it just below full scale.
By default the R:G:B exposure ratios are kept, so the lamp balance does not
change. With balance=True each channel is metered on its own, so every
channel's highlights land at the target. That is a hardware white balance on
the highlights: the weakest channel (often blue, or whichever dye layer is
densest on a faded slide) gets a longer exposure and so more real signal and
bit depth than any later digital correction could give it.
"""

from __future__ import annotations

import logging
from dataclasses import replace

import numpy as np

from .imaging import decode_line
from .protocol import Coolscan, ScanSettings

log = logging.getLogger("coolscan.meter")

DEFAULT_RGB = (1200.0, 1200.0, 1000.0)  # default exposure per channel, microseconds


def looks_empty(img: np.ndarray, full_scale: int) -> bool:
    """True if the scan is essentially all black (no picture, no film base).

    A real LS-40 + SA-21 sometimes scans a slot past the end of the strip without
    reporting "no film" and returns an all-black image (2026-12-09).
    """
    rgb = img[..., :3]
    return float(np.percentile(rgb.max(axis=2), 99.9)) < full_scale * 0.02


def clipped_fraction(img: np.ndarray, full_scale: int) -> list[float]:
    """Fraction of image pixels (mount excluded) at full scale, per channel."""
    rgb = img[..., :3]
    frame = rgb.max(axis=2) > full_scale * 0.03  # exclude the black mount
    if not frame.any():
        return [0.0, 0.0, 0.0]
    # within 1/256 of full scale counts as clipped
    return [float((rgb[..., c][frame] >= full_scale - (full_scale >> 8)).mean()) for c in range(3)]


def _quick_scan(cs: Coolscan, base: ScanSettings, rgb: tuple[float, float, float]) -> np.ndarray:
    """An 8-bit preview at the lowest resolution with exposure `rgb`, uninverted, no AE or autofocus."""
    s = replace(base, preview=True, negative=False, infrared=False, samples_per_scan=1,
                ae=False, aewb=False, autofocus=False, exposure=1.0, exposure_rgb=rgb,
                preview_resolution=cs.info.resx_min or None)
    g = cs.start(s)
    rows = [decode_line(raw, g) for raw in cs.iter_lines(g, s)]
    cs.finish()
    return np.stack(rows)


def meter_exposure(cs: Coolscan, base: ScanSettings, *, target: float = 0.90, percentile: float = 99.9,
                   start_factor: float = 0.35, max_factor: float = 4.0, tries: int = 4,
                   balance: bool = False) -> tuple[float, float, float]:
    """Return per-channel exposure values that put the frame's highlights at `target` of full scale.

    balance=False scales all channels by one factor (the brightest channel sets it);
    balance=True gives each channel its own factor.

    For negatives the measurement is made on the un-inverted film, so the clear
    film base (the brightest part) is what gets kept below clipping.
    """
    ref = tuple(base.exposure_rgb) if base.exposure_rgb else DEFAULT_RGB
    factor = start_factor
    for attempt in range(tries):
        rgb = tuple(e * factor for e in ref)
        img = _quick_scan(cs, base, rgb).astype(np.float64)
        frame = img.max(axis=2) > 255 * 0.03  # 8-bit preview; leave out the black mount
        if frame.sum() < 100:
            log.warning("metering: frame looks empty/black; keeping exposure factor %.2f", factor)
            return rgb
        pc = [float(np.percentile(img[..., c][frame], percentile)) for c in range(3)]
        p = max(pc)
        log.info("metering pass %d: exposure x%.3f -> highlights at %.0f/255 (R %.0f, G %.0f, B %.0f)",
                 attempt + 1, factor, p, *pc)
        if p >= 250:  # still clipped: can't measure, back off and retry
            factor *= 0.35
            continue
        if balance:
            facs = []
            for c in range(3):
                f = factor * (target * 255.0) / max(pc[c], 1.0)
                if f > max_factor:
                    log.warning("metering: %s channel very dense, capping at x%.1f of default", "RGB"[c], max_factor)
                    f = max_factor
                facs.append(f)
            out = tuple(e * f for e, f in zip(ref, facs))
            log.info("metered exposure (balanced): x%.3f, x%.3f, x%.3f of default (R,G,B = %.0f, %.0f, %.0f)",
                     *facs, *out)
            return out
        new = factor * (target * 255.0) / max(p, 1.0)
        if new > max_factor:
            log.warning("metering: dense frame, capping exposure at x%.1f of default", max_factor)
            new = max_factor
        log.info("metered exposure: x%.3f of default (R,G,B = %.0f, %.0f, %.0f)", new, *(e * new for e in ref))
        return tuple(e * new for e in ref)
    log.warning("metering: highlights still clipped at x%.3f; using that", factor)
    return tuple(e * factor for e in ref)
