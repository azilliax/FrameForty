// SPDX-License-Identifier: GPL-2.0-only
#include "fileio.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>

#include "deflate.hpp"
#include <stdexcept>

namespace cs {

namespace {

struct File {
    FILE* f;
    explicit File(const std::string& p, const char* mode) : f(open_file(p, mode)) {
        if (!f) throw std::runtime_error("Can't open " + p + ": " + std::strerror(errno));
    }
    ~File() { if (f) std::fclose(f); }
    void put(const void* p, size_t n, const std::string& path) {
        if (n && std::fwrite(p, 1, n, f) != n) throw std::runtime_error("Write failed: " + path);
    }
};

void le16(Bytes& b, uint32_t v) { b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8)); }
void le32(Bytes& b, uint32_t v) { le16(b, v & 0xFFFF); le16(b, v >> 16); }

}  // namespace

// ---------------------------------------------------------------- TIFF

void write_tiff(const std::string& path, const Image& img, const TiffMeta& meta) {
    if (img.c != 1 && img.c != 3) throw std::invalid_argument("TIFF: 1 or 3 channels only");
    const int bps = img.bits == 16 ? 2 : 1;
    const size_t row = size_t(img.w) * img.c * bps;
    const int rows_per_strip = std::max(1, int((1 << 18) / std::max<size_t>(row, 1)));  // strips of ~256 KiB
    const int nstrips = (img.h + rows_per_strip - 1) / rows_per_strip;

    // Layout: header, pixel data, then the extra blocks and the directory.
    const uint32_t data_off = 8;
    const uint64_t data_len = uint64_t(row) * img.h;
    if (data_len + 65536 + meta.icc.size() + meta.description.size() > 0xFFFFFFF0ull)
        throw std::runtime_error("image too large for a classic TIFF");
    Bytes extra;  // after the pixel data
    uint32_t extra_off = data_off + uint32_t(data_len);
    auto add_extra = [&](const void* p, size_t n) {  // word-aligned, as TIFF requires; returns its offset
        if ((extra_off + extra.size()) & 1) extra.push_back(0);
        uint32_t at = extra_off + uint32_t(extra.size());
        extra.insert(extra.end(), (const uint8_t*)p, (const uint8_t*)p + n);
        return at;
    };
    Bytes bpsv;
    for (int i = 0; i < img.c; i++) le16(bpsv, uint32_t(bps * 8));
    uint32_t bps_off = img.c > 1 ? add_extra(bpsv.data(), bpsv.size()) : 0;
    Bytes offs, counts;
    for (int s = 0; s < nstrips; s++) {
        int r0 = s * rows_per_strip, r1 = std::min(img.h, r0 + rows_per_strip);
        le32(offs, data_off + uint32_t(row * r0));
        le32(counts, uint32_t(row * (r1 - r0)));
    }
    uint32_t offs_off = nstrips > 1 ? add_extra(offs.data(), offs.size()) : 0;
    uint32_t counts_off = nstrips > 1 ? add_extra(counts.data(), counts.size()) : 0;
    std::string desc = meta.description;
    uint32_t desc_off = 0;
    if (!desc.empty()) desc_off = desc.size() + 1 > 4 ? add_extra(desc.c_str(), desc.size() + 1) : 0;
    Bytes rational;
    le32(rational, uint32_t(meta.dpi));
    le32(rational, 1);
    uint32_t xres_off = meta.dpi ? add_extra(rational.data(), 8) : 0;
    uint32_t yres_off = meta.dpi ? add_extra(rational.data(), 8) : 0;
    uint32_t icc_off = meta.icc.empty() ? 0 : add_extra(meta.icc.data(), meta.icc.size());
    if ((extra_off + extra.size()) & 1) extra.push_back(0);
    uint32_t ifd_off = extra_off + uint32_t(extra.size());

    // Directory entries in ascending tag order: 256/257 width/height, 258 bits per sample,
    // 259 compression (none), 262 photometric (2 RGB, 1 black is zero), 270 description,
    // 273 strip offsets, 277 samples per pixel, 278 rows per strip, 279 strip byte counts,
    // 282/283 resolution, 284 planar configuration (chunky), 296 resolution unit (inch),
    // 34675 ICC profile. Types: 2 ASCII, 3 SHORT, 4 LONG, 5 RATIONAL, 7 UNDEFINED. A value
    // of 4 bytes or less is stored in the entry itself, otherwise its offset.
    struct Entry { uint16_t tag, type; uint32_t count, value; };
    std::vector<Entry> e;
    e.push_back({256, 4, 1, uint32_t(img.w)});
    e.push_back({257, 4, 1, uint32_t(img.h)});
    e.push_back({258, 3, uint32_t(img.c), img.c > 1 ? bps_off : uint32_t(bps * 8)});
    e.push_back({259, 3, 1, 1});
    e.push_back({262, 3, 1, img.c == 3 ? 2u : 1u});
    if (!desc.empty()) {
        uint32_t v = desc_off;
        if (!desc_off) { v = 0; std::memcpy(&v, desc.c_str(), desc.size() + 1); }
        e.push_back({270, 2, uint32_t(desc.size() + 1), v});
    }
    e.push_back({273, 4, uint32_t(nstrips), nstrips > 1 ? offs_off : data_off});
    e.push_back({277, 3, 1, uint32_t(img.c)});
    e.push_back({278, 4, 1, uint32_t(rows_per_strip)});
    e.push_back({279, 4, uint32_t(nstrips), nstrips > 1 ? counts_off : uint32_t(data_len)});
    if (meta.dpi) {
        e.push_back({282, 5, 1, xres_off});
        e.push_back({283, 5, 1, yres_off});
    }
    e.push_back({284, 3, 1, 1});
    if (meta.dpi) e.push_back({296, 3, 1, 2});
    if (!meta.icc.empty()) e.push_back({34675, 7, uint32_t(meta.icc.size()), icc_off});

    Bytes ifd;
    le16(ifd, uint32_t(e.size()));
    for (auto& x : e) {
        le16(ifd, x.tag);
        le16(ifd, x.type);
        le32(ifd, x.count);
        if (x.type == 3 && x.count == 1) { le16(ifd, x.value); le16(ifd, 0); }
        else if (x.tag == 270 && !desc_off) { ifd.insert(ifd.end(), (uint8_t*)&x.value, (uint8_t*)&x.value + 4); }
        else le32(ifd, x.value);
    }
    le32(ifd, 0);

    File f(path, "wb");
    Bytes hdr{'I', 'I', 42, 0};
    le32(hdr, ifd_off);
    f.put(hdr.data(), hdr.size(), path);
    Bytes buf(row);
    for (int y = 0; y < img.h; y++) {
        const uint16_t* p = &img.px[size_t(y) * img.w * img.c];
        if (bps == 2) {
            for (size_t i = 0; i < size_t(img.w) * img.c; i++) { buf[2 * i] = uint8_t(p[i]); buf[2 * i + 1] = uint8_t(p[i] >> 8); }
        } else {
            for (size_t i = 0; i < size_t(img.w) * img.c; i++) buf[i] = uint8_t(p[i]);
        }
        f.put(buf.data(), row, path);
    }
    f.put(extra.data(), extra.size(), path);
    f.put(ifd.data(), ifd.size(), path);
}

Image read_tiff(const std::string& path, TiffMeta* meta) {
    std::vector<uint8_t> d;
    {
        File in(path, "rb");
        uint8_t buf[1 << 16];
        size_t k;
        while ((k = std::fread(buf, 1, sizeof buf, in.f)) > 0) d.insert(d.end(), buf, buf + k);
    }
    if (d.size() < 8) throw std::runtime_error(path + ": not a TIFF");
    bool le = d[0] == 'I';
    if (!(d[0] == d[1] && (d[0] == 'I' || d[0] == 'M'))) throw std::runtime_error(path + ": not a TIFF");
    auto u16 = [&](size_t o) -> uint32_t {
        if (o + 2 > d.size()) throw std::runtime_error(path + ": truncated");
        return le ? uint32_t(d[o]) | uint32_t(d[o + 1]) << 8 : uint32_t(d[o]) << 8 | d[o + 1];
    };
    auto u32 = [&](size_t o) -> uint32_t { return le ? u16(o) | u16(o + 2) << 16 : u16(o) << 16 | u16(o + 2); };
    if (u16(2) == 43) throw std::runtime_error(path + ": BigTIFF isn't supported");
    size_t ifd = u32(4);
    uint32_t n = u16(ifd);
    std::map<int, std::vector<uint32_t>> tags;
    std::map<int, std::pair<size_t, size_t>> raw;  // tag -> (offset, length) of its data
    for (uint32_t i = 0; i < n; i++) {
        size_t o = ifd + 2 + 12 * i;
        int tag = int(u16(o)), type = int(u16(o + 2));
        uint32_t count = u32(o + 4);
        size_t sz = type == 3 ? 2 : (type == 4 ? 4 : (type == 5 ? 8 : 1));
        size_t len = sz * count, at = len <= 4 ? o + 8 : u32(o + 8);
        if (raw.count(tag)) continue;  // keep the first (tifffile adds a second ImageDescription: its JSON)
        raw[tag] = {at, len};
        std::vector<uint32_t> vals;
        if (type == 3 || type == 4)
            for (uint32_t k = 0; k < count && k < 1u << 20; k++) vals.push_back(type == 3 ? u16(at + 2 * k) : u32(at + 4 * k));
        if (type == 5) vals = {u32(at), u32(at + 4)};
        tags[tag] = vals;
    }
    auto one = [&](int tag, uint32_t def) { auto it = tags.find(tag); return it == tags.end() || it->second.empty() ? def : it->second[0]; };
    int w = int(one(256, 0)), h = int(one(257, 0)), spp = int(one(277, 1)), bits = int(one(258, 8));
    if (one(259, 1) != 1) throw std::runtime_error(path + ": compressed TIFFs aren't supported");
    if (spp > 1 && one(284, 1) != 1) throw std::runtime_error(path + ": planar TIFFs aren't supported");
    if (bits != 8 && bits != 16) throw std::runtime_error(path + ": only 8- and 16-bit TIFFs are supported");
    auto& offs = tags[273];
    auto& counts = tags[279];
    int rps = int(one(278, uint32_t(h)));
    Image img(h, w, spp, bits);
    size_t row = size_t(w) * spp * (bits / 8);
    for (size_t s = 0; s < offs.size(); s++) {
        int r0 = int(s) * rps;
        for (int r = r0; r < std::min(h, r0 + rps); r++) {
            size_t at = offs[s] + row * size_t(r - r0);
            if (at + row > d.size() || (s < counts.size() && row * size_t(r - r0 + 1) > counts[s]))
                throw std::runtime_error(path + ": truncated image data");
            uint16_t* p = &img.px[size_t(r) * w * spp];
            if (bits == 16) {
                for (size_t i = 0; i < size_t(w) * spp; i++) p[i] = uint16_t(u16(at + 2 * i));
            } else {
                for (size_t i = 0; i < size_t(w) * spp; i++) p[i] = d[at + i];
            }
        }
    }
    if (meta) {
        *meta = {};
        if (raw.count(270)) {
            auto [at, len] = raw[270];
            if (at + len <= d.size()) meta->description.assign((const char*)&d[at], strnlen((const char*)&d[at], len));
        }
        if (tags.count(282) && tags[282].size() == 2 && tags[282][1]) meta->dpi = int(tags[282][0] / tags[282][1]);
        if (raw.count(34675)) {
            auto [at, len] = raw[34675];
            if (at + len <= d.size()) meta->icc.assign(d.begin() + long(at), d.begin() + long(at + len));
        }
    }
    return img;
}

// ---------------------------------------------------------------- PNG

void write_png(const std::string& path, const Image& img) {
    if (img.c != 1 && img.c != 3) throw std::invalid_argument("PNG: 1 or 3 channels only");
    Bytes raw;
    raw.reserve(size_t(img.h) * (size_t(img.w) * img.c + 1));
    for (int y = 0; y < img.h; y++) {
        raw.push_back(0);  // filter: none
        const uint16_t* p = &img.px[size_t(y) * img.w * img.c];
        for (size_t i = 0; i < size_t(img.w) * img.c; i++) raw.push_back(uint8_t(std::min<uint16_t>(p[i], 255)));
    }
    Bytes z = zlib_compress(raw.data(), raw.size());
    File f(path, "wb");
    const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    f.put(sig, 8, path);
    auto chunk = [&](const char* type, const Bytes& data) {
        Bytes c;
        put32(c, uint32_t(data.size()));
        c.insert(c.end(), type, type + 4);
        c.insert(c.end(), data.begin(), data.end());
        uint32_t crc = crc32(c.data() + 4, c.size() - 4);
        put32(c, crc);
        f.put(c.data(), c.size(), path);
    };
    Bytes ihdr;
    put32(ihdr, uint32_t(img.w));
    put32(ihdr, uint32_t(img.h));
    for (int v : {8, img.c == 3 ? 2 : 0, 0, 0, 0}) ihdr.push_back(uint8_t(v));
    chunk("IHDR", ihdr);
    chunk("IDAT", z);
    chunk("IEND", {});
}

}  // namespace cs
