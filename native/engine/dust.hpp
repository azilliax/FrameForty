// SPDX-License-Identifier: GPL-2.0-only
// Infrared dust and scratch removal (port of coolscan/dust.py). Dyes are nearly
// transparent to infrared, so the IR channel shows what blocks light physically. Each
// pixel is compared with the local upper envelope of log IR (a closing) and thresholded
// against the local noise, with hysteresis (seed pixels, grown into weaker neighbours).
#pragma once

#include "filters.hpp"

namespace cs {

// Depths are in natural-log units of IR below the local envelope (0.25 = IR cut by ~22%).
struct DustParams {
    int window = 20;                      // closing radius, px: marks narrower than 2*window+1 are found
    double seed_sigma = 7.0, seed_min = 0.25;  // seed: depth > seed_sigma x local noise and > seed_min
    double grow_sigma = 3.0, grow_min = 0.07;  // grown into pixels deeper than these
    int grow_px = 2;                      // extra dilation of the final mask (soft edges, RGB/IR blur)
    double film_level = 0.25;             // IR below this x its 75th percentile is mount, not film
    int edge_margin = 0;  // px ignored inside the film edge; 0 = window
    int noise_block = 128;                // px: tile size of the local noise estimate
    // The thresholds scaled by 1/sensitivity: 2 halves them (fainter dust), 0.5 doubles them.
    static DustParams for_sensitivity(double sensitivity);
};

struct DustResult {
    Mask mask, film;  // pixels corrected; the film area (outside the mount)
    double fraction() const;  // of the film area
};

// Pixels inside the slide window: IR well above the dark mount.
Mask film_area(const Plane& ir, double level = 0.25);
// Find dust and scratches in a linear IR channel.
DustResult detect_dust(const Plane& ir, const DustParams& p = {});
// Detect dust in `ir` and fill it in `rgb`.
Image remove_dust(const Image& rgb, const Image& ir, const DustParams& p, DustResult* res = nullptr);

}  // namespace cs
