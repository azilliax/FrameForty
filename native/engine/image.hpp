// SPDX-License-Identifier: GPL-2.0-only
// Images: decoding scanner lines (port of coolscan/imaging.py) and small helpers.
#pragma once

#include <cstdint>
#include <vector>

#include "protocol.hpp"

namespace cs {

// Interleaved H x W x C samples. `bits` is 8 or 16: 8-bit images keep values 0..255.
struct Image {
    int h = 0, w = 0, c = 0, bits = 16;
    std::vector<uint16_t> px;

    Image() = default;
    Image(int h, int w, int c, int bits) : h(h), w(w), c(c), bits(bits), px(size_t(h) * w * c, 0) {}
    uint16_t& at(int y, int x, int ch) { return px[(size_t(y) * w + x) * c + ch]; }
    uint16_t at(int y, int x, int ch) const { return px[(size_t(y) * w + x) * c + ch]; }
    int full() const { return bits == 16 ? 65535 : 255; }
    bool empty() const { return px.empty(); }
    Image channels(int first, int count) const;  // e.g. channels(0, 3) = RGB, channels(3, 1) = IR
};

// Decode one line as delivered: colour-planar (all R, then G, B, IR); 8-bit lines with an
// odd width carry one pad byte before each plane; 16-bit samples are big-endian and
// right-aligned and get shifted up to use the full 16 bits (as SANE does). Writes row y.
void decode_line(const uint8_t* raw, size_t n, const Geometry& g, int samples, Image& img, int y);

// numpy.percentile with linear interpolation (the default), over `v` (reordered in place).
double percentile(std::vector<double>& v, double q);
double percentile(std::vector<float>& v, double q);

// Rendering for viewing: a fixed gamma (no stretch), or a per-channel auto-levels stretch.
// Both give 8-bit images; the stretch clips highlights and shifts colours, the gamma shows
// what the scan really captured.
Image gamma_8bit(const Image& rgb, double gamma = 2.2);
Image auto_levels_8bit(const Image& rgb, double low_pct = 0.5, double high_pct = 99.5);

Image rotate_cw(const Image& img, int degrees);  // 0, 90, 180, 270 clockwise

// Metering helpers (coolscan/metering.py).
// Whether a scan is essentially all black (no picture, no film base).
bool looks_empty(const Image& img);
// Fraction of picture pixels (black mount excluded) at full scale, per channel R, G, B.
std::array<double, 3> clipped_fraction(const Image& img);

}  // namespace cs
