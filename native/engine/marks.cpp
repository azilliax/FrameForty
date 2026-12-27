// SPDX-License-Identifier: GPL-2.0-only
#include "marks.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace cs {

MarkParams MarkParams::for_sensitivity(double sensitivity) {
    if (sensitivity <= 0) throw std::invalid_argument("sensitivity must be positive");
    MarkParams p;
    double k = 1.0 / sensitivity;
    p.seed_sigma = std::max(4.0, p.seed_sigma * k);
    p.line_sigma = std::max(3.0, p.line_sigma * k);
    return p;
}

double MarkResult::fraction() const { return mask.size() ? double(mask.count()) / double(mask.size()) : 0.0; }

std::string MarkResult::describe() const {
    return strf("%d specks and %d scratches, %.2f%% of the picture", specks, scratches, fraction() * 100);
}

namespace {

Plane mul(const Plane& a, const Plane& b) {
    Plane o(a.h, a.w);
    for (size_t i = 0; i < o.size(); i++) o.v[i] = a.v[i] * b.v[i];
    return o;
}

Plane weights(const Mask& exclude) {
    Plane w(exclude.h, exclude.w);
    for (size_t i = 0; i < w.size(); i++) w.v[i] = exclude.v[i] ? 0.f : 1.f;
    return w;
}

// Mean of `a` over a box around each pixel, the excluded pixels left out.
Plane masked_mean(const Plane& a, const Plane& w, int r) {
    Plane num = box_sum(mul(a, w), r), den = box_sum(w, r);
    for (size_t i = 0; i < num.size(); i++) num.v[i] /= std::max(den.v[i], 1.f);
    return num;
}

// Standard deviation of `a` over a box around each pixel, the excluded pixels left out.
Plane local_sd(const Plane& a, const Mask& exclude, int r) {
    Plane w = weights(exclude);
    Plane s0 = box_sum(w, r), aw = mul(a, w);
    Plane mu = box_sum(aw, r), sq = box_sum(mul(aw, a), r);
    Plane o(a.h, a.w);
    for (size_t i = 0; i < o.size(); i++) {
        float n = std::max(s0.v[i], 1.f), m = mu.v[i] / n;
        o.v[i] = std::sqrt(std::max(sq.v[i] / n - m * m, 0.f));
    }
    return o;
}

const auto MAD = [](std::vector<float>& v) { return mad(v); };

// a moved by (dy, dx) whole pixels (Python round: half to even), edges repeated.
void shift_into(const Plane& a, double fdy, double fdx, Plane& out) {
    int dy = int(std::nearbyint(fdy)), dx = int(std::nearbyint(fdx));
    out.h = a.h;
    out.w = a.w;
    out.v.resize(a.size());
    for (int y = 0; y < a.h; y++) {
        int sy = std::clamp(y - dy, 0, a.h - 1);
        const float* src = &a.v[size_t(sy) * a.w];
        float* dst = &out.v[size_t(y) * a.w];
        for (int x = 0; x < a.w; x++) dst[x] = src[std::clamp(x - dx, 0, a.w - 1)];
    }
}

// Small dense marks on smooth film. `density` = -log(transmission).
Mask detect_specks(const Plane& density, const MarkParams& p, int& count) {
    int h = density.h, w = density.w;
    Mask ones(h, w, true);
    auto contrast = [&](const Mask& exclude) {
        Plane bg = masked_mean(density, weights(exclude), p.background);
        Plane c(h, w);
        for (size_t i = 0; i < c.size(); i++) c.v[i] = density.v[i] - bg.v[i];
        return c;
    };
    auto noise_of = [&](const Plane& c) {
        Plane n = block_stat_map(c, ones, p.noise_block, MAD, 0.02f);
        for (float& x : n.v) x = std::max(x, 1e-4f);
        return n;
    };
    Plane c = contrast(Mask(h, w));
    Plane noise = noise_of(c);
    // again with the marks left out of their own background
    Mask strong(h, w);
    for (size_t i = 0; i < strong.size(); i++) strong.v[i] = c.v[i] > 3 * noise.v[i];
    c = contrast(dilate(strong, 2));
    noise = noise_of(c);
    Mask seed(h, w), grow(h, w);
    for (size_t i = 0; i < seed.size(); i++) {
        seed.v[i] = c.v[i] > float(p.seed_sigma) * noise.v[i];
        grow.v[i] = c.v[i] > float(p.grow_sigma) * noise.v[i];
    }
    Mask cand = reconstruct(seed, grow, 2 * p.speck_len);
    int n = 0;
    auto lab = label(cand, n);
    count = 0;
    if (n == 0) return cand;
    Plane tex = local_sd(density, dilate(cand, 2), p.texture_radius);
    for (size_t i = 0; i < tex.size(); i++) tex.v[i] /= noise.v[i];
    Components comp = components(lab, n, h, w, tex);
    std::vector<uint8_t> ok(static_cast<size_t>(n) + 1, 0);
    for (int k = 1; k <= n; k++) {
        ok[size_t(k)] = comp.size[size_t(k)] <= p.speck_len && comp.mean[size_t(k)] <= p.smooth;
        count += ok[size_t(k)];
    }
    Mask out(h, w);
    for (size_t i = 0; i < out.size(); i++) out.v[i] = ok[size_t(lab[i])];
    return out;
}

// Thin straight dense ridges on smooth film, found on a half-size image.
Mask detect_scratches(const Plane& density, const MarkParams& p, int& count) {
    int H = density.h, W = density.w, h = H / 2, w = W / 2;
    count = 0;
    if (h < 4 || w < 4) return Mask(H, W);
    Plane d2(h, w);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            d2.at(y, x) = (density.at(2 * y, 2 * x) + density.at(2 * y, 2 * x + 1) + density.at(2 * y + 1, 2 * x) +
                           density.at(2 * y + 1, 2 * x + 1)) / 4.f;
    // Line filter: the mean along a segment at each angle, minus the means of the parallel
    // segments line_side out on either side (the smaller of the two differences, so only a
    // ridge denser than both sides answers); the best angle wins.
    Plane best(h, w, -std::numeric_limits<float>::infinity());
    Plane acc(h, w), sh, s1, s2;
    const double PI = 3.14159265358979323846;
    for (int k = 0; k < p.angles; k++) {
        double a = k * PI / p.angles, ty = std::sin(a), tx = std::cos(a);
        std::fill(acc.v.begin(), acc.v.end(), 0.f);
        for (int s = -p.line_half; s <= p.line_half; s++) {
            shift_into(d2, s * ty, s * tx, sh);
            for (size_t i = 0; i < acc.size(); i++) acc.v[i] += sh.v[i];
        }
        float norm = float(2 * p.line_half + 1);
        for (float& v : acc.v) v /= norm;
        double ny = tx * p.line_side, nx = -ty * p.line_side;
        shift_into(acc, ny, nx, s1);
        shift_into(acc, -ny, -nx, s2);
        for (size_t i = 0; i < acc.size(); i++) {
            float ridge = std::min(acc.v[i] - s1.v[i], acc.v[i] - s2.v[i]);
            best.v[i] = std::max(best.v[i], ridge);
        }
    }
    Mask ones(h, w, true);
    std::vector<float> t = best.v;
    float med = median(t);
    Plane spread = block_stat_map(best, ones, p.noise_block / 2, MAD, 0.01f);
    Mask line(h, w);
    for (size_t i = 0; i < line.size(); i++) line.v[i] = (best.v[i] - med) / std::max(spread.v[i], 1e-5f) > p.line_sigma;
    int n = 0;
    auto lab = label(line, n);
    if (n == 0) return Mask(H, W);
    // grain: spread of the high-passed half-size image
    Plane hp = box_mean(d2, 1);
    for (size_t i = 0; i < hp.size(); i++) hp.v[i] = d2.v[i] - hp.v[i];
    Plane grain = block_stat_map(hp, ones, p.noise_block / 2, MAD, 0.01f);
    Plane tex = local_sd(d2, dilate(line, 1), p.texture_radius - 2);
    for (size_t i = 0; i < tex.size(); i++) tex.v[i] /= std::max(grain.v[i], 1e-5f);
    Components comp = components(lab, n, h, w, tex);
    // Other lines close by: each line is left out of the texture measure, so a railing's
    // bars would make each other look like scratches on smooth film.
    Plane lf(h, w);
    for (size_t i = 0; i < lf.size(); i++) lf.v[i] = line.v[i];
    Plane crowd = box_sum(lf, p.crowd_radius);
    for (float& v : crowd.v) v /= float(2 * p.crowd_radius + 1);
    Components cc = components(lab, n, h, w, crowd);
    std::vector<uint8_t> ok(static_cast<size_t>(n) + 1, 0);
    for (int k = 1; k <= n; k++) {
        size_t K = size_t(k);
        double width = std::max(comp.area[K] / std::max(comp.size[K], 1.0), 1.0);  // area / length
        ok[K] = comp.size[K] >= p.line_len && width <= p.line_width && comp.mean[K] <= p.line_smooth &&
                cc.mean[K] <= p.line_crowd * width;
        count += ok[K];
    }
    Mask full(H, W);
    for (int y = 0; y < 2 * h; y++)
        for (int x = 0; x < 2 * w; x++) full.at(y, x) = ok[size_t(lab[size_t(y / 2) * w + x / 2])];
    return full;
}

}  // namespace

MarkResult detect_marks(const Image& img, const MarkParams& p) {
    double t0 = now_s();
    int h = img.h, w = img.w;
    Plane density(h, w);
    for (size_t i = 0; i < density.size(); i++) {
        float s = 0;
        for (int c = 0; c < img.c; c++) s += float(img.px[i * img.c + size_t(c)]);
        density.v[i] = -std::log(std::max(s / float(img.c), 1.f));
    }
    MarkResult res;
    Mask specks = detect_specks(density, p, res.specks);
    // Specks out first: a speck answers the line filter at every angle and would come back
    // as a short fat "scratch" around it.
    if (res.specks) {
        Mask sm = dilate(specks, 2);
        Plane bg = masked_mean(density, weights(sm), 8);
        for (size_t i = 0; i < density.size(); i++)
            if (sm.v[i]) density.v[i] = bg.v[i];
    }
    Mask scratches = detect_scratches(density, p, res.scratches);
    res.mask = dilate(specks | scratches, p.grow_px);
    res.seconds = now_s() - t0;
    return res;
}

Image remove_marks(const Image& img, const MarkParams& p, MarkResult* out) {
    MarkResult res = detect_marks(img, p);
    Image cleaned = img;
    if (res.mask.any()) {
        double t0 = now_s();
        cleaned = inpaint(img, res.mask, nullptr, 10);
        res.seconds += now_s() - t0;
    }
    if (out) *out = std::move(res);
    return cleaned;
}

}  // namespace cs
