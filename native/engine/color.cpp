// SPDX-License-Identifier: GPL-2.0-only
#include "color.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "dust.hpp"

namespace cs {

std::string ColorResult::describe() const {
    // raw scans are 0-65535; a converted negative is 0-1
    bool raw = std::max({white[0], white[1], white[2]}) > 2;
    auto f = [&](const double* v) {
        return raw ? strf("%.0f, %.0f, %.0f", v[0], v[1], v[2]) : strf("%.4f, %.4f, %.4f", v[0], v[1], v[2]);
    };
    return "black (" + f(black) + "), white (" + f(white) +
           strf("), midtone gamma (%.2f, %.2f, %.2f)", gamma[0], gamma[1], gamma[2]);
}

namespace {

std::pair<int, int> longest_run(const std::vector<bool>& flags) {
    std::pair<int, int> best{0, int(flags.size())};
    int blen = -1, start = -1;
    for (int i = 0; i <= int(flags.size()); i++) {
        bool f = i < int(flags.size()) && flags[size_t(i)];
        if (f && start < 0) {
            start = i;
        } else if (!f && start >= 0) {
            if (i - start > blen) {
                blen = i - start;
                best = {start, i};
            }
            start = -1;
        }
    }
    return best;
}

}  // namespace

Mask film_window(const FImage& rgb, double level) {
    // every other row and column (rgb[::2, ::2] in Python), brightest channel
    int h = (rgb.h + 1) / 2, w = (rgb.w + 1) / 2;
    Plane lum(h, w);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float m = rgb.at(2 * y, 2 * x, 0);
            for (int c = 1; c < 3; c++) m = std::max(m, rgb.at(2 * y, 2 * x, c));
            lum.at(y, x) = m;
        }
    std::vector<float> tmp = lum.v;
    double thr = level * percentile(tmp, 99.5);
    std::vector<bool> rows(static_cast<size_t>(h)), cols(static_cast<size_t>(w));
    std::vector<float> line;
    for (int y = 0; y < h; y++) {
        line.assign(lum.v.begin() + long(y) * w, lum.v.begin() + long(y + 1) * w);
        rows[size_t(y)] = percentile(line, 90) > thr;
    }
    for (int x = 0; x < w; x++) {
        line.resize(size_t(h));
        for (int y = 0; y < h; y++) line[size_t(y)] = lum.at(y, x);
        cols[size_t(x)] = percentile(line, 90) > thr;
    }
    auto [r0, r1] = longest_run(rows);
    auto [c0, c1] = longest_run(cols);
    Mask m(rgb.h, rgb.w);
    for (int y = r0 * 2; y < std::min(rgb.h, r1 * 2); y++)
        for (int x = c0 * 2; x < std::min(rgb.w, c1 * 2); x++) m.at(y, x) = 1;
    return m;
}

Mask picture_area(const FImage& rgb, const Image* ir) {
    Mask film = ir ? film_area(channel(*ir, 0)) : film_window(rgb);
    int margin = std::max(4, int(std::min(rgb.h, rgb.w) * 0.015));
    Mask inner = erode(film, margin);
    return inner.count() > 1000 ? inner : film;
}

ColorResult analyse(const FImage& rgb, const Mask& area, const ColorParams& p) {
    // sample: the area's pixels in raster order, every step-th if there are many (the
    // same pixels as numpy's nonzero()[::step], so the percentiles match)
    std::vector<size_t> idx;
    for (size_t i = 0; i < area.size(); i++)
        if (area.v[i]) idx.push_back(i);
    const size_t max_n = 400000;
    if (idx.size() > max_n) {
        size_t step = idx.size() / max_n + 1;
        std::vector<size_t> s;
        for (size_t k = 0; k < idx.size(); k += step) s.push_back(idx[k]);
        idx.swap(s);
    }
    size_t n = idx.size();
    ColorResult res;
    std::vector<double> ch(n);
    for (int c = 0; c < 3; c++) {
        for (size_t k = 0; k < n; k++) ch[k] = rgb.px[idx[k] * rgb.c + size_t(c)];
        std::vector<double> t = ch;
        double lo = percentile(t, p.black_pct), hi = percentile(t, p.white_pct);
        if (hi - lo < 1e-6 * std::max(hi, 1.0)) hi = lo + 1.0;
        res.black[c] = lo;
        res.white[c] = hi;
    }
    // log levels of the pixels inside (0.01, 0.99) in every channel (negative; 0 = white)
    std::vector<std::array<double, 3>> L;
    for (size_t k = 0; k < n; k++) {
        std::array<double, 3> v;
        bool ok = true;
        for (int c = 0; c < 3; c++) {
            double lev = (rgb.px[idx[k] * rgb.c + size_t(c)] - res.black[c]) / (res.white[c] - res.black[c]);
            ok &= lev > 0.01 && lev < 0.99;
            v[size_t(c)] = std::log(lev);
        }
        if (ok) L.push_back(v);
    }
    if (L.size() < 100 || p.strength <= 0) return res;
    double means[3] = {0, 0, 0};
    for (auto& v : L)
        for (int c = 0; c < 3; c++) means[c] += v[size_t(c)];
    for (double& m : means) m /= double(L.size());
    // grey world in log space: equal mean log level in every channel
    double target = (means[0] + means[1] + means[2]) / 3.0;
    double g[3];
    for (int c = 0; c < 3; c++) g[c] = target / means[c];
    // refine on the most neutral pixels (smallest spread between channels after balancing)
    std::vector<double> spread(L.size());
    for (int it = 0; it < 3; it++) {
        for (size_t k = 0; k < L.size(); k++) {
            double b0 = L[k][0] * g[0], b1 = L[k][1] * g[1], b2 = L[k][2] * g[2];
            double m = (b0 + b1 + b2) / 3.0;
            spread[k] = std::sqrt(((b0 - m) * (b0 - m) + (b1 - m) * (b1 - m) + (b2 - m) * (b2 - m)) / 3.0);
        }
        std::vector<double> t = spread;
        double q = percentile(t, p.neutral_frac * 100.0);
        double num[3] = {0, 0, 0}, den[3] = {0, 0, 0};
        size_t sel = 0;
        for (size_t k = 0; k < L.size(); k++) {
            if (spread[k] > q) continue;
            sel++;
            double tk = (L[k][0] * g[0] + L[k][1] * g[1] + L[k][2] * g[2]) / 3.0;  // its neutral level
            for (int c = 0; c < 3; c++) {
                num[c] += L[k][size_t(c)] * tk;
                den[c] += L[k][size_t(c)] * L[k][size_t(c)];
            }
        }
        if (sel < 50) break;
        // least squares: the gamma that best maps each channel onto the neutral level
        for (int c = 0; c < 3; c++) g[c] = num[c] / std::max(den[c], 1e-12);
        double mg = (means[0] * g[0] + means[1] * g[1] + means[2] * g[2]) / 3.0;
        for (double& x : g) x *= target / mg;  // keep overall brightness
    }
    for (int c = 0; c < 3; c++)
        res.gamma[c] = std::clamp(1.0 + p.strength * (g[c] - 1.0), 1.0 / p.max_gamma, p.max_gamma);
    return res;
}

Image apply_color(const FImage& rgb, const ColorResult& r, const ColorParams& p) {
    Image out(rgb.h, rgb.w, 3, 16);
    size_t n = size_t(rgb.h) * rgb.w;
    float black[3], range[3], gam[3];
    for (int c = 0; c < 3; c++) {
        black[c] = float(r.black[c]);
        range[c] = float(r.white[c] - r.black[c]);
        gam[c] = float(r.gamma[c]);
    }
    auto encode = [](float v) {  // linear 0..1 to 16-bit sRGB
        double lin = std::clamp(double(v), 0.0, 1.0);
        double e = lin <= 0.0031308 ? lin * 12.92 : 1.055 * std::pow(lin, 1 / 2.4) - 0.055;
        return uint16_t(std::nearbyint(e * 65535.0));
    };
    for (size_t i = 0; i < n; i++) {
        float v[3];
        for (int c = 0; c < 3; c++) {
            float t = (rgb.px[i * rgb.c + size_t(c)] - black[c]) / range[c];
            v[c] = std::pow(std::clamp(t, 0.f, 1.f), gam[c]);
        }
        if (p.saturation != 1.0) {  // around the luminance (Rec. 709 weights)
            float y = 0.2126f * v[0] + 0.7152f * v[1] + 0.0722f * v[2];
            for (float& x : v) x = y + float(p.saturation) * (x - y);
        }
        for (int c = 0; c < 3; c++) out.px[i * 3 + size_t(c)] = encode(v[c]);
    }
    return out;
}

Image correct_color(const FImage& rgb, const Image* ir, const ColorParams& p, ColorResult* res) {
    ColorResult r = analyse(rgb, picture_area(rgb, ir), p);
    if (res) *res = r;
    return apply_color(rgb, r, p);
}

// ---------------------------------------------------------------- ICC profile

namespace {

void be32(Bytes& b, uint32_t v) { put32(b, v); }
void s15(Bytes& b, double v) { be32(b, uint32_t(int32_t(std::lround(v * 65536.0)))); }
void sig(Bytes& b, const char* s) { b.insert(b.end(), s, s + 4); }
void pad4(Bytes& b) {
    while (b.size() % 4) b.push_back(0);
}

Bytes xyz_tag(double x, double y, double z) {
    Bytes b;
    sig(b, "XYZ ");
    be32(b, 0);
    s15(b, x);
    s15(b, y);
    s15(b, z);
    return b;
}

Bytes build_srgb() {
    // tag data
    Bytes desc;
    const char* name = "sRGB IEC61966-2.1 (Coolscan)";
    sig(desc, "desc");
    be32(desc, 0);
    be32(desc, uint32_t(std::strlen(name) + 1));
    desc.insert(desc.end(), name, name + std::strlen(name) + 1);
    be32(desc, 0);  // Unicode language
    be32(desc, 0);  // Unicode count
    desc.push_back(0);
    desc.push_back(0);  // ScriptCode code
    desc.push_back(0);  // ScriptCode count
    desc.insert(desc.end(), 67, 0);
    Bytes cprt;
    const char* text = "No copyright, use freely";
    sig(cprt, "text");
    be32(cprt, 0);
    cprt.insert(cprt.end(), text, text + std::strlen(text) + 1);
    Bytes curv;
    sig(curv, "curv");
    be32(curv, 0);
    const int N = 1024;
    be32(curv, N);
    for (int i = 0; i < N; i++) {
        double e = double(i) / (N - 1);
        double lin = e <= 0.04045 ? e / 12.92 : std::pow((e + 0.055) / 1.055, 2.4);
        put16(curv, uint32_t(std::lround(lin * 65535.0)));
    }
    struct Tag {
        const char* sig;
        Bytes data;
        int share;  // index of an earlier tag whose data this one shares, or -1
    };
    std::vector<Tag> tags = {
        {"desc", desc, -1},
        {"cprt", cprt, -1},
        {"wtpt", xyz_tag(0.9642, 1.0, 0.8249), -1},  // D50 (PCS)
        // sRGB primaries adapted to D50 (Bradford), as in the usual sRGB profiles
        {"rXYZ", xyz_tag(0.4360747, 0.2225045, 0.0139322), -1},
        {"gXYZ", xyz_tag(0.3850649, 0.7168786, 0.0971045), -1},
        {"bXYZ", xyz_tag(0.1430804, 0.0606169, 0.7141733), -1},
        {"rTRC", curv, -1},
        {"gTRC", {}, 6},
        {"bTRC", {}, 6},
    };
    size_t table = 128 + 4 + 12 * tags.size();
    Bytes data;
    std::vector<std::pair<uint32_t, uint32_t>> where(tags.size());
    for (size_t i = 0; i < tags.size(); i++) {
        if (tags[i].share >= 0) {
            where[i] = where[size_t(tags[i].share)];
            continue;
        }
        pad4(data);
        where[i] = {uint32_t(table + data.size()), uint32_t(tags[i].data.size())};
        data.insert(data.end(), tags[i].data.begin(), tags[i].data.end());
    }
    pad4(data);
    uint32_t total = uint32_t(table + data.size());
    Bytes p;
    be32(p, total);
    be32(p, 0);            // preferred CMM
    be32(p, 0x02100000);   // version 2.1
    sig(p, "mntr");
    sig(p, "RGB ");
    sig(p, "XYZ ");
    for (uint32_t v : {2026u, 12u, 12u, 0u, 0u, 0u}) put16(p, v);  // date
    sig(p, "acsp");
    be32(p, 0);            // platform
    be32(p, 0);            // flags
    be32(p, 0);            // manufacturer
    be32(p, 0);            // model
    be32(p, 0);
    be32(p, 0);            // attributes
    be32(p, 0);            // rendering intent: perceptual
    s15(p, 0.9642);
    s15(p, 1.0);
    s15(p, 0.8249);        // PCS illuminant D50
    be32(p, 0);            // creator
    p.insert(p.end(), 44, 0);  // ID (v2: reserved) + reserved
    be32(p, uint32_t(tags.size()));
    for (size_t i = 0; i < tags.size(); i++) {
        sig(p, tags[i].sig);
        be32(p, where[i].first);
        be32(p, where[i].second);
    }
    p.insert(p.end(), data.begin(), data.end());
    return p;
}

}  // namespace

const Bytes& srgb_icc_profile() {
    static const Bytes profile = build_srgb();
    return profile;
}

}  // namespace cs
