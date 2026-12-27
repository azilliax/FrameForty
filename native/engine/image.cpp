// SPDX-License-Identifier: GPL-2.0-only
#include "image.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace cs {

Image Image::channels(int first, int count) const {
    Image out(h, w, count, bits);
    for (size_t i = 0, n = size_t(h) * w; i < n; i++)
        for (int k = 0; k < count; k++) out.px[i * count + k] = px[i * c + first + k];
    return out;
}

void decode_line(const uint8_t* raw, size_t n, const Geometry& g, int samples, Image& img, int y) {
    int w = g.width, nc = g.n_colors, odd = g.odd_padding;
    if (g.bytes_per_pixel == 1) {
        size_t stride = size_t(w + odd), need = size_t(samples) * nc * stride;
        if (n < need) throw std::runtime_error(strf("line too short: %zu < %zu bytes", n, need));
        for (int ch = 0; ch < nc; ch++)
            for (int x = 0; x < w; x++) {
                if (samples == 1) {
                    img.at(y, x, ch) = raw[ch * stride + odd + x];
                } else {
                    double sum = 0;
                    for (int s = 0; s < samples; s++) sum += raw[(size_t(s) * nc + ch) * stride + odd + x];
                    img.at(y, x, ch) = uint16_t(uint8_t(sum / samples + 0.5));
                }
            }
    } else {
        size_t need = size_t(samples) * nc * w * 2;
        if (n < need) throw std::runtime_error(strf("line too short: %zu < %zu bytes", n, need));
        for (int ch = 0; ch < nc; ch++)
            for (int x = 0; x < w; x++) {
                uint16_t v;
                if (samples == 1) {
                    v = uint16_t(get16(raw + 2 * (size_t(ch) * w + x)));
                } else {
                    double sum = 0;
                    for (int s = 0; s < samples; s++) sum += get16(raw + 2 * ((size_t(s) * nc + ch) * w + x));
                    v = uint16_t(sum / samples + 0.5);
                }
                img.at(y, x, ch) = uint16_t(v << g.shift_bits);
            }
    }
}

template <class T>
static double percentile_t(std::vector<T>& v, double q) {
    if (v.empty()) return 0.0;
    double pos = (double(v.size()) - 1) * q / 100.0;
    size_t lo = size_t(std::floor(pos));
    std::nth_element(v.begin(), v.begin() + long(lo), v.end());
    double a = double(v[lo]);
    if (lo + 1 >= v.size()) return a;
    double b = double(*std::min_element(v.begin() + long(lo) + 1, v.end()));
    // numpy's linear interpolation: a + (b - a) * frac, computed as numpy does it
    double frac = pos - double(lo);
    return frac >= 0.5 ? b - (b - a) * (1 - frac) : a + (b - a) * frac;
}
double percentile(std::vector<double>& v, double q) { return percentile_t(v, q); }
double percentile(std::vector<float>& v, double q) { return percentile_t(v, q); }

Image gamma_8bit(const Image& rgb, double gamma) {
    Image out(rgb.h, rgb.w, rgb.c, 8);
    double full = rgb.full();
    uint8_t lut[65536];
    int n = rgb.full() + 1;
    for (int i = 0; i < n; i++)
        lut[i] = uint8_t(std::pow(std::clamp(i / full, 0.0, 1.0), 1.0 / gamma) * 255.0 + 0.5);
    for (size_t i = 0; i < rgb.px.size(); i++) out.px[i] = lut[rgb.px[i]];
    return out;
}

Image auto_levels_8bit(const Image& rgb, double low_pct, double high_pct) {
    Image out(rgb.h, rgb.w, rgb.c, 8);
    size_t n = size_t(rgb.h) * rgb.w;
    std::vector<double> ch(n);
    for (int c = 0; c < rgb.c; c++) {
        for (size_t i = 0; i < n; i++) ch[i] = rgb.px[i * rgb.c + c];
        std::vector<double> tmp = ch;
        double lo = percentile(tmp, low_pct), hi = percentile(tmp, high_pct);
        if (hi <= lo) hi = lo + 1;
        for (size_t i = 0; i < n; i++)
            out.px[i * rgb.c + c] = uint16_t(std::clamp((ch[i] - lo) / (hi - lo) * 255.0 + 0.5, 0.0, 255.0));
    }
    return out;
}

Image rotate_cw(const Image& img, int degrees) {
    int k = ((degrees / 90) % 4 + 4) % 4;
    if (k == 0) return img;
    bool swap = k % 2 == 1;
    Image out(swap ? img.w : img.h, swap ? img.h : img.w, img.c, img.bits);
    for (int y = 0; y < img.h; y++)
        for (int x = 0; x < img.w; x++) {
            int ny, nx;
            if (k == 1) { ny = x; nx = img.h - 1 - y; }
            else if (k == 2) { ny = img.h - 1 - y; nx = img.w - 1 - x; }
            else { ny = img.w - 1 - x; nx = y; }
            for (int c = 0; c < img.c; c++) out.at(ny, nx, c) = img.at(y, x, c);
        }
    return out;
}

bool looks_empty(const Image& img) {
    // A real LS-40 + SA-21 sometimes scans a slot past the strip's end as all black, without
    // reporting "no film" (2026-12-09).
    size_t n = size_t(img.h) * img.w;
    std::vector<double> mx(n);
    for (size_t i = 0; i < n; i++) {
        int m = 0;
        for (int c = 0; c < 3; c++) m = std::max<int>(m, img.px[i * img.c + c]);
        mx[i] = m;
    }
    return percentile(mx, 99.9) < img.full() * 0.02;
}

std::array<double, 3> clipped_fraction(const Image& img) {
    // Fraction of pixels (mount excluded) at full scale, per channel.
    int full = img.full();
    size_t n = size_t(img.h) * img.w, frame = 0;
    std::array<size_t, 3> clip{0, 0, 0};
    for (size_t i = 0; i < n; i++) {
        const uint16_t* p = &img.px[i * img.c];
        if (std::max({p[0], p[1], p[2]}) <= full * 0.03) continue;  // the black mount
        frame++;
        for (int c = 0; c < 3; c++)
            if (p[c] >= full - (full >> 8)) clip[size_t(c)]++;  // within 1/256 of full scale
    }
    if (!frame) return {0, 0, 0};
    return {double(clip[0]) / frame, double(clip[1]) / frame, double(clip[2]) / frame};
}

}  // namespace cs
