// SPDX-License-Identifier: GPL-2.0-only
#include "deflate.hpp"

#include <algorithm>
#include <array>

namespace cs {

namespace {

// Writes bits least-significant first, as deflate does.
struct BitWriter {
    std::vector<uint8_t>& out;
    uint32_t acc = 0;
    int nbits = 0;
    void put(uint32_t bits, int n) {
        acc |= bits << nbits;
        nbits += n;
        while (nbits >= 8) {
            out.push_back(uint8_t(acc));
            acc >>= 8;
            nbits -= 8;
        }
    }
    // Huffman codes are sent most-significant bit first.
    void put_code(uint32_t code, int n) {
        uint32_t r = 0;
        for (int i = 0; i < n; i++) r |= ((code >> i) & 1u) << (n - 1 - i);
        put(r, n);
    }
    void flush() {
        if (nbits > 0) out.push_back(uint8_t(acc));
        acc = 0;
        nbits = 0;
    }
};

// Fixed Huffman code for a literal/length symbol (RFC 1951, 3.2.6).
void put_litlen(BitWriter& w, int sym) {
    if (sym < 144) w.put_code(uint32_t(0x30 + sym), 8);
    else if (sym < 256) w.put_code(uint32_t(0x190 + sym - 144), 9);
    else if (sym < 280) w.put_code(uint32_t(sym - 256), 7);
    else w.put_code(uint32_t(0xC0 + sym - 280), 8);
}

constexpr std::array<int, 29> LEN_BASE = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                          31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr std::array<int, 29> LEN_EXTRA = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                           2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr std::array<int, 30> DIST_BASE = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                           193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr std::array<int, 30> DIST_EXTRA = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                            6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

void put_match(BitWriter& w, int len, int dist) {
    int li = int(std::upper_bound(LEN_BASE.begin(), LEN_BASE.end(), len) - LEN_BASE.begin()) - 1;
    put_litlen(w, 257 + li);
    if (LEN_EXTRA[size_t(li)]) w.put(uint32_t(len - LEN_BASE[size_t(li)]), LEN_EXTRA[size_t(li)]);
    int di = int(std::upper_bound(DIST_BASE.begin(), DIST_BASE.end(), dist) - DIST_BASE.begin()) - 1;
    w.put_code(uint32_t(di), 5);  // fixed distance codes: 5 bits
    if (DIST_EXTRA[size_t(di)]) w.put(uint32_t(dist - DIST_BASE[size_t(di)]), DIST_EXTRA[size_t(di)]);
}

uint32_t adler32(const uint8_t* d, size_t n) {
    uint32_t a = 1, b = 0;
    while (n) {
        size_t k = std::min<size_t>(n, 5552);  // largest run before the sums can overflow
        n -= k;
        while (k--) {
            a += *d++;
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    return (b << 16) | a;
}

}  // namespace

std::vector<uint8_t> zlib_compress(const uint8_t* data, size_t n) {
    constexpr int WINDOW = 32768, MIN_MATCH = 3, MAX_MATCH = 258, MAX_CHAIN = 64;
    constexpr int HASH_BITS = 15;
    std::vector<uint8_t> out;
    out.reserve(n / 2 + 64);
    out.push_back(0x78);  // deflate, 32 KiB window
    out.push_back(0x9C);  // default level; (0x78 << 8 | 0x9C) % 31 == 0
    BitWriter w{out};
    w.put(1, 1);  // one final block
    w.put(1, 2);  // fixed Huffman codes
    // head: latest position of each 3-byte hash; prev: the position before it with the same
    // hash, a ring over the window. Greedy matching, at most MAX_CHAIN candidates each.
    std::vector<int32_t> head(size_t(1) << HASH_BITS, -1), prev(WINDOW, -1);
    auto hash = [&](size_t i) {
        return (uint32_t(data[i]) << 10 ^ uint32_t(data[i + 1]) << 5 ^ uint32_t(data[i + 2])) & ((1u << HASH_BITS) - 1);
    };
    auto insert = [&](size_t i) {
        if (i + MIN_MATCH > n) return;
        uint32_t h = hash(i);
        prev[i % WINDOW] = head[h];
        head[h] = int32_t(i);
    };
    size_t i = 0;
    while (i < n) {
        int best_len = 0, best_dist = 0;
        if (i + MIN_MATCH <= n) {
            int32_t cand = head[hash(i)];
            int max_len = int(std::min<size_t>(MAX_MATCH, n - i));
            for (int chain = 0; cand >= 0 && chain < MAX_CHAIN; chain++) {
                size_t c = size_t(cand);
                if (i - c > size_t(WINDOW - 1)) break;
                // quick reject: a longer match must also agree at best_len
                if (data[c + size_t(best_len)] == data[i + size_t(best_len)] || best_len == 0) {
                    int l = 0;
                    while (l < max_len && data[c + size_t(l)] == data[i + size_t(l)]) l++;
                    if (l > best_len) {
                        best_len = l;
                        best_dist = int(i - c);
                        if (l == max_len) break;
                    }
                }
                int32_t nxt = prev[c % WINDOW];
                if (nxt >= cand) break;  // stale entry from an older position in the ring
                cand = nxt;
            }
        }
        if (best_len >= MIN_MATCH) {
            put_match(w, best_len, best_dist);
            for (int k = 0; k < best_len; k++) insert(i + size_t(k));
            i += size_t(best_len);
        } else {
            put_litlen(w, data[i]);
            insert(i);
            i++;
        }
    }
    put_litlen(w, 256);  // end of block
    w.flush();
    if (out.size() > n + n / 16000 * 5 + 7) {  // more than the stored blocks below take, about
        // Incompressible (noise): stored blocks are smaller than fixed codes.
        out.resize(2);
        for (size_t at = 0; at < n || at == 0; at += 65535) {
            size_t len = std::min<size_t>(65535, n - at);
            out.push_back(at + len >= n ? 1 : 0);  // BFINAL, BTYPE 00 (stored)
            out.push_back(uint8_t(len));
            out.push_back(uint8_t(len >> 8));
            out.push_back(uint8_t(~len));
            out.push_back(uint8_t(~len >> 8));
            out.insert(out.end(), data + at, data + at + len);
            if (n == 0) break;
        }
    }
    uint32_t a = adler32(data, n);
    for (int s = 24; s >= 0; s -= 8) out.push_back(uint8_t(a >> s));
    return out;
}

uint32_t crc32(const uint8_t* data, size_t n, uint32_t crc) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t k = 0; k < 256; k++) {
            uint32_t c = k;
            for (int j = 0; j < 8; j++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[k] = c;
        }
        return t;
    }();
    crc = ~crc;
    for (size_t k = 0; k < n; k++) crc = table[(crc ^ data[k]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

}  // namespace cs
