// SPDX-License-Identifier: GPL-2.0-only
// A small zlib-format compressor (RFC 1950/1951: LZ77 with hash chains, fixed Huffman
// codes) and CRC-32, for PNG files. The engine needs no compression library, so it builds
// the same on macOS and Windows (which has no system zlib).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace cs {

// zlib stream (header, deflate data, Adler-32) of `data`.
std::vector<uint8_t> zlib_compress(const uint8_t* data, size_t n);

// CRC-32 as used by PNG and zlib's crc32(); `crc` continues an earlier value.
uint32_t crc32(const uint8_t* data, size_t n, uint32_t crc = 0);

}  // namespace cs
