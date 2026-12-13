// SPDX-License-Identifier: GPL-2.0-only
// Dust and scratch removal without infrared, for black-and-white negatives (port of
// coolscan/marks.py). Silver blocks infrared, so marks are found in the picture itself:
// specks (small, far above the grain, on smooth film) and scratches (thin straight
// ridges, denser than the film on both sides, on smooth film, not among other lines).
#pragma once

#include <string>

#include "filters.hpp"

namespace cs {

struct MarkParams {
    int background = 5;
    double seed_sigma = 8.0, grow_sigma = 3.0;
    int speck_len = 30;
    double smooth = 3.2;
    int texture_radius = 8;
    int line_half = 15, line_side = 2, angles = 16;
    double line_sigma = 6.0;
    int line_len = 15;
    double line_smooth = 2.0, line_crowd = 1.6;
    int crowd_radius = 8;
    double line_width = 4.0;
    int grow_px = 1;
    int noise_block = 128;
    static MarkParams for_sensitivity(double sensitivity);
};

struct MarkResult {
    Mask mask;
    int specks = 0, scratches = 0;
    double seconds = 0;
    double fraction() const;
    std::string describe() const;
};

MarkResult detect_marks(const Image& img, const MarkParams& p = {});
// Detect and fill dust and scratches in a linear B&W negative.
Image remove_marks(const Image& img, const MarkParams& p, MarkResult* res = nullptr);

}  // namespace cs
