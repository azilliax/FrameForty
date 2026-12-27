"""Turn raw scan lines into images and write them to disk."""

from __future__ import annotations

import numpy as np

from .protocol import Geometry


def decode_line(raw: bytes, g: Geometry, samples: int = 1) -> np.ndarray:
    """Decode one line as delivered by the scanner.

    The scanner sends each line colour-planar: all R samples, then G, then B
    (then IR). 8-bit lines with an odd width carry one pad byte in front of
    each plane. 16-bit samples are big-endian and right-aligned, so they are
    shifted up to use the full 16-bit range (as SANE does). With multi-sampling
    each line holds `samples` such sets of planes, which are averaged.

    Returns an array of shape (width, n_colors), dtype uint8 or uint16.
    """
    w, n, odd = g.width, g.n_colors, g.odd_padding
    if g.bytes_per_pixel == 1:
        buf = np.frombuffer(raw, dtype=np.uint8)
        stride = w + odd
        need = samples * n * stride
        if buf.size < need:
            raise ValueError(f"line too short: {buf.size} < {need} bytes")
        planes = buf[:need].reshape(samples, n, stride)[:, :, odd:odd + w]
        if samples > 1:
            out = (planes.astype(np.float64).mean(axis=0) + 0.5).astype(np.uint8)
        else:
            out = planes[0]
    else:
        buf = np.frombuffer(raw, dtype=">u2")
        need = samples * n * w
        if buf.size < need:
            raise ValueError(f"line too short: {buf.size * 2} < {need * 2} bytes")
        planes = buf[:need].reshape(samples, n, w)
        if samples > 1:
            out = (planes.astype(np.float64).mean(axis=0) + 0.5).astype(np.uint16)
        else:
            out = planes[0].astype(np.uint16)
        if g.shift_bits:
            out = (out << g.shift_bits).astype(np.uint16)
    return np.ascontiguousarray(out.T)


def split_rgb_ir(img: np.ndarray):
    """(H, W, C) -> (rgb, ir or None)."""
    if img.shape[2] == 4:
        return img[:, :, :3], img[:, :, 3]
    return img, None


def auto_levels_8bit(rgb: np.ndarray, low_pct: float = 0.5, high_pct: float = 99.5) -> np.ndarray:
    """Quick per-channel stretch to 8-bit for eyeballing a scan (not colour-accurate)."""
    out = np.empty(rgb.shape, dtype=np.uint8)
    for c in range(rgb.shape[2]):
        ch = rgb[:, :, c].astype(np.float64)
        lo, hi = np.percentile(ch, [low_pct, high_pct])
        if hi <= lo:
            hi = lo + 1
        out[:, :, c] = np.clip((ch - lo) / (hi - lo) * 255.0 + 0.5, 0, 255).astype(np.uint8)
    return out


def gamma_8bit(rgb: np.ndarray, full_scale: int, gamma: float = 2.2) -> np.ndarray:
    """Render linear scanner data for viewing: fixed gamma, no per-channel stretch.

    Unlike auto_levels_8bit this does not clip highlights or shift colours, so
    the proof shows what the scan really captured.
    """
    v = np.clip(rgb.astype(np.float64) / full_scale, 0.0, 1.0) ** (1.0 / gamma)
    return (v * 255.0 + 0.5).astype(np.uint8)


def write_tiff(path: str, img: np.ndarray, dpi: int | None = None, description: str = "",
               icc: bytes | None = None) -> None:
    """Write an RGB or single-channel TIFF, with resolution, description and ICC profile if given."""
    import tifffile

    photometric = "rgb" if img.ndim == 3 and img.shape[2] == 3 else "minisblack"
    kwargs = {}
    if icc:
        kwargs["iccprofile"] = icc
    if dpi:
        kwargs["resolution"] = (dpi, dpi)
        kwargs["resolutionunit"] = "INCH"
    tifffile.imwrite(path, img, photometric=photometric, description=description or None, **kwargs)


def write_png(path: str, img8: np.ndarray) -> None:
    """Write an 8-bit image as PNG."""
    from PIL import Image

    Image.fromarray(img8).save(path)
