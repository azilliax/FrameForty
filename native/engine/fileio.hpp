// SPDX-License-Identifier: GPL-2.0-only
// TIFF and PNG files without outside libraries (PNG uses zlib, part of macOS).
#pragma once

#include <string>

#include "image.hpp"

namespace cs {

struct TiffMeta {
    std::string description;
    int dpi = 0;     // 0 = none
    Bytes icc;       // ICC profile, empty = none
};

// Baseline uncompressed TIFF, little-endian: 1 channel (grey) or 3 (RGB), 8 or 16 bit.
void write_tiff(const std::string& path, const Image& img, const TiffMeta& meta = {});

// Reads uncompressed, chunky (interleaved) 8/16-bit TIFFs in either byte order, as the
// app and Python's tifffile write them. Throws std::runtime_error otherwise.
Image read_tiff(const std::string& path, TiffMeta* meta = nullptr);

// 8-bit PNG (grey or RGB).
void write_png(const std::string& path, const Image& img8);

}  // namespace cs
