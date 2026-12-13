// SPDX-License-Identifier: GPL-2.0-only
// Negative conversion and film-type detection (port of coolscan/negative.py).
// Colour negatives: divide by the film base (orange mask), invert in log space
// (positive = (base / value)^(1/0.6)). Black-and-white: density averaged over R, G, B,
// positive = 10^(D/0.65), greyscale. Detection tells slides, colour and B&W negatives apart.
#pragma once

#include <string>

#include "filters.hpp"

namespace cs {

enum class Film { Positive, Colour, BW };
const char* film_name(Film f);  // "positive", "colour", "bw"

struct NegativeResult {
    double base[3]{};
    int base_rows = 0;  // clear-film rows the base was measured on (0: percentile fallback)
    std::string describe() const;
};

// Linear positive (0..1, 0 outside the film window) from a linear negative scan.
FImage invert_negative(const Image& rgb, bool mono, NegativeResult* res = nullptr, double gamma = 0);

// Whether a linear raw scan is an (uninverted) colour negative, and why.
bool looks_negative(const Image& rgb, std::string* why = nullptr);
// "colour", "bw" (negatives) or "positive" for a linear raw scan, and why.
Film film_type(const Image& rgb, std::string* why = nullptr);

}  // namespace cs
