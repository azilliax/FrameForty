// SPDX-License-Identifier: GPL-2.0-only
// Infrared dust and scratch removal (port of coolscan/dust.py). Dyes are nearly
// transparent to infrared, so the IR channel shows what blocks light physically. Each
// pixel is compared with the local upper envelope of log IR (a closing) and thresholded
// against the local noise, with hysteresis (seed pixels, grown into weaker neighbours).
#pragma once

#include "filters.hpp"

namespace cs {

struct DustParams {
    int window = 20;
    double seed_sigma = 7.0, seed_min = 0.25;
    double grow_sigma = 3.0, grow_min = 0.07;
    int grow_px = 2;
    double film_level = 0.25;
    int edge_margin = 0;  // 0 = window
    int noise_block = 128;
    static DustParams for_sensitivity(double sensitivity);
};

struct DustResult {
    Mask mask, film;
    double fraction() const;  // of the film area
};

// Pixels inside the slide window: IR well above the dark mount.
Mask film_area(const Plane& ir, double level = 0.25);
DustResult detect_dust(const Plane& ir, const DustParams& p = {});
// Detect dust in `ir` and fill it in `rgb`.
Image remove_dust(const Image& rgb, const Image& ir, const DustParams& p, DustResult* res = nullptr);

}  // namespace cs
