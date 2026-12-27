// SPDX-License-Identifier: GPL-2.0-only
// Dust and scratch removal without infrared, for black-and-white negatives (port of
// coolscan/marks.py). Silver blocks infrared, so marks are found in the picture itself:
// specks (small, far above the grain, on smooth film) and scratches (thin straight
// ridges, denser than the film on both sides, on smooth film, not among other lines).
#pragma once

#include <string>

#include "filters.hpp"

namespace cs {

// Tuning of the mark detection. Specks are found at full size, scratches on a half-size
// image (the line_ values are in half-size pixels).
struct MarkParams {
    int background = 5;  // px: radius of the local mean a speck is compared with
    // A speck must exceed seed_sigma grain sigmas somewhere and includes its pixels above
    // grow_sigma.
    double seed_sigma = 8.0, grow_sigma = 3.0;
    int speck_len = 30;  // px: larger marks aren't specks (scratches are found separately)
    double smooth = 3.2;  // film around a mark: local spread / grain spread at most this
    int texture_radius = 8;  // px: radius of that local spread
    // Line segments 2*line_half+1 long; the film each side of a line is line_side out;
    // `angles` orientations evenly over 180 degrees.
    int line_half = 15, line_side = 2, angles = 16;
    double line_sigma = 6.0;  // line response over its own noise
    int line_len = 15;  // the shortest scratch
    // line_smooth: as `smooth`, for scratches. line_crowd: line pixels within crowd_radius,
    // per row of the box, over the line's own width; more is parallel picture structure
    // (a railing's bars), not a scratch.
    double line_smooth = 2.0, line_crowd = 1.6;
    int crowd_radius = 8;
    double line_width = 4.0;  // wider isn't a scratch
    int grow_px = 1;  // px: extra dilation of the final mask
    int noise_block = 128;  // px: block size of the local noise estimate
    // seed_sigma and line_sigma scaled by 1/sensitivity (with floors of 4 and 3): 2 catches
    // fainter marks, at more risk to picture detail.
    static MarkParams for_sensitivity(double sensitivity);
};

// What detect_marks() found and how long it (and the fill) took.
struct MarkResult {
    Mask mask;  // pixels filled
    int specks = 0, scratches = 0;
    double seconds = 0;
    double fraction() const;  // of the picture
    std::string describe() const;
};

// Find specks and scratches in a linear B&W negative (any number of channels, averaged).
MarkResult detect_marks(const Image& img, const MarkParams& p = {});
// Detect and fill dust and scratches in a linear B&W negative.
Image remove_marks(const Image& img, const MarkParams& p, MarkResult* res = nullptr);

}  // namespace cs
