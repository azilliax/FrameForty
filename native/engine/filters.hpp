// SPDX-License-Identifier: GPL-2.0-only
// Image filters for processing (ports of the helpers in coolscan/dust.py and marks.py):
// float planes and masks, square max/min/box filters, morphology, block statistics,
// connected components and inpainting.
#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "image.hpp"

namespace cs {

// One channel of floats (float32, as the Python code computes).
struct Plane {
    int h = 0, w = 0;
    std::vector<float> v;
    Plane() = default;
    Plane(int h, int w, float fill = 0.f) : h(h), w(w), v(size_t(h) * w, fill) {}
    float& at(int y, int x) { return v[size_t(y) * w + x]; }
    float at(int y, int x) const { return v[size_t(y) * w + x]; }
    size_t size() const { return v.size(); }
};

// One boolean per pixel, as bytes.
struct Mask {
    int h = 0, w = 0;
    std::vector<uint8_t> v;  // 0 / 1
    Mask() = default;
    Mask(int h, int w, bool fill = false) : h(h), w(w), v(size_t(h) * w, fill ? 1 : 0) {}
    uint8_t& at(int y, int x) { return v[size_t(y) * w + x]; }
    uint8_t at(int y, int x) const { return v[size_t(y) * w + x]; }
    size_t size() const { return v.size(); }
    size_t count() const;  // pixels set
    bool any() const;
};

// H x W x C floats, interleaved (linear positives after negative conversion, 0..1).
struct FImage {
    int h = 0, w = 0, c = 0;
    std::vector<float> px;
    FImage() = default;
    FImage(int h, int w, int c) : h(h), w(w), c(c), px(size_t(h) * w * c, 0.f) {}
    float& at(int y, int x, int ch) { return px[(size_t(y) * w + x) * c + ch]; }
    float at(int y, int x, int ch) const { return px[(size_t(y) * w + x) * c + ch]; }
};

FImage to_float(const Image& img);    // the same values, as floats
// Channel c as floats (same values).
Plane channel(const Image& img, int c);
Plane channel(const FImage& img, int c);

// Pixelwise and, or, not (masks of the same size).
Mask operator&(const Mask& a, const Mask& b);
Mask operator|(const Mask& a, const Mask& b);
Mask operator~(const Mask& a);

// Max / min over a (2r+1)^2 square, clipped at the image edge.
Plane max_filter(const Plane& a, int r);
Plane min_filter(const Plane& a, int r);
// Mean / sum over a (2r+1)^2 square, the image reflected at its edges (numpy "reflect").
Plane box_mean(const Plane& a, int r);
Plane box_sum(const Plane& a, int r);
// Grow / shrink a mask by r px (a (2r+1)^2 square).
Mask dilate(const Mask& m, int r);
Mask erode(const Mask& m, int r);
// Grow `seeds` inside `allowed` (8-connected), at most `max_iter` steps.
Mask reconstruct(const Mask& seeds, const Mask& allowed, int max_iter = 400);

// fn over the valid pixels of each block x block tile (tiles with fewer than block^2/8
// valid pixels are empty and get the median of the others), then resized to full size
// bilinearly as Pillow does.
Plane block_stat_map(const Plane& a, const Mask& valid, int block, const std::function<float(std::vector<float>&)>& fn,
                     float def);

// numpy.median (mean of the two middle values for an even count; NaN if empty).
float median(std::vector<float>& v);   // reorders v
double median(std::vector<double>& v);
float mad(std::vector<float>& v);      // median absolute deviation / 0.674 (a sigma)

// 8-connected components: labels (0 = background, 1..n in raster order of first pixel).
std::vector<int32_t> label(const Mask& m, int& n);
// Per component: size across (bounding-box diagonal), area and the mean of `value`,
// indexed by label (entry 0 is the background).
struct Components {
    std::vector<double> size, area, mean;
};
Components components(const std::vector<int32_t>& lab, int n, int h, int w, const Plane& value);

// Fill masked pixels of every channel from nearby unmasked (and `valid`) pixels:
// normalised convolution at growing radii, then Laplace smoothing. Pixels outside the
// mask are untouched.
Image inpaint(const Image& img, const Mask& mask, const Mask* valid = nullptr, int smooth_iter = 30);

}  // namespace cs
