// SPDX-License-Identifier: GPL-2.0-only
// Automatic colour and fade correction (port of coolscan/color.py): per-channel black
// and white points over the picture area, a per-channel midtone gamma (grey world in
// log space, refined on the most neutral pixels), optional saturation, sRGB encoding.
#pragma once

#include <string>

#include "filters.hpp"

namespace cs {

struct ColorParams {
    double black_pct = 0.1, white_pct = 99.9;
    double strength = 1.0;    // 0 = levels only
    double saturation = 1.0;
    double neutral_frac = 0.25;
    double max_gamma = 2.0;
};

struct ColorResult {
    double black[3]{}, white[3]{}, gamma[3]{1, 1, 1};
    std::string describe() const;
};

// Film window from RGB alone: the rectangle of rows / columns that aren't uniformly dark.
Mask film_window(const FImage& rgb, double level = 0.03);
// Where statistics are taken: the film area (from IR when there is one), minus a margin.
Mask picture_area(const FImage& rgb, const Image* ir);
ColorResult analyse(const FImage& rgb, const Mask& area, const ColorParams& p);
Image apply_color(const FImage& rgb, const ColorResult& r, const ColorParams& p);  // 16-bit sRGB
Image correct_color(const FImage& rgb, const Image* ir, const ColorParams& p, ColorResult* res = nullptr);

// An sRGB ICC profile (v2) to embed in output TIFFs.
const Bytes& srgb_icc_profile();

}  // namespace cs
