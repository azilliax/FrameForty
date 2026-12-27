// SPDX-License-Identifier: GPL-2.0-only
// Automatic colour and fade correction (port of coolscan/color.py): per-channel black
// and white points over the picture area, a per-channel midtone gamma (grey world in
// log space, refined on the most neutral pixels), optional saturation, sRGB encoding.
#pragma once

#include <string>

#include "filters.hpp"

namespace cs {

struct ColorParams {
    double black_pct = 0.1, white_pct = 99.9;  // percentiles taken as each channel's black and white points
    double strength = 1.0;    // 0 = levels only, 1 = full midtone balance
    double saturation = 1.0;  // 1 = unchanged
    double neutral_frac = 0.25;  // fraction of most-neutral pixels the balance is refined on
    double max_gamma = 2.0;      // midtone gammas are limited to [1/max_gamma, max_gamma]
};

// What analyse() found, per channel R, G, B: black and white points in the input's units
// (0-65535 for a raw scan, 0-1 for a converted negative) and the midtone gamma.
struct ColorResult {
    double black[3]{}, white[3]{}, gamma[3]{1, 1, 1};
    std::string describe() const;
};

// Film window from RGB alone: the rectangle of rows / columns that aren't uniformly dark.
// Brightness alone can't tell a slide mount from a dark area of the picture, but a mount
// row or column is dark all the way across. `level`: fraction of the bright end (99.5th
// percentile) below which a row's 90th percentile counts as dark.
Mask film_window(const FImage& rgb, double level = 0.03);
// Where statistics are taken: the film area (from IR when there is one: the dyes are
// transparent to infrared, so only the mount is dark there), minus a margin.
Mask picture_area(const FImage& rgb, const Image* ir);
// Black and white points and midtone gammas from the pixels in `area`.
ColorResult analyse(const FImage& rgb, const Mask& area, const ColorParams& p);
Image apply_color(const FImage& rgb, const ColorResult& r, const ColorParams& p);  // 16-bit sRGB
// analyse() over picture_area(), then apply_color(): linear RGB in, 16-bit sRGB out.
Image correct_color(const FImage& rgb, const Image* ir, const ColorParams& p, ColorResult* res = nullptr);

// An sRGB ICC profile (v2) to embed in output TIFFs.
const Bytes& srgb_icc_profile();

}  // namespace cs
