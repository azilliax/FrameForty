// SPDX-License-Identifier: GPL-2.0-only
#include "dust.hpp"

#include <algorithm>
#include <cmath>

namespace cs {

DustParams DustParams::for_sensitivity(double sensitivity) {
    if (sensitivity <= 0) throw std::invalid_argument("sensitivity must be positive");
    DustParams p;
    double k = 1.0 / sensitivity;
    p.seed_sigma *= k;
    p.seed_min *= k;
    p.grow_sigma *= k;
    p.grow_min *= k;
    return p;
}

double DustResult::fraction() const {
    size_t f = film.count();
    return f ? double(mask.count()) / double(f) : 0.0;
}

Mask film_area(const Plane& ir, double level) {
    std::vector<float> tmp = ir.v;
    float thr = float(percentile(tmp, 75) * level);
    // Small dark specks inside the film must stay film: close holes up to ~60 px, with a
    // "not film" border first so a narrow mount strip at the image edge isn't filled in.
    int r = 30, pad = 2 * r + 1;
    Mask big(ir.h + 2 * pad, ir.w + 2 * pad);
    for (int y = 0; y < ir.h; y++)
        for (int x = 0; x < ir.w; x++) big.at(y + pad, x + pad) = ir.at(y, x) > thr;
    Mask closed = erode(dilate(big, r), r);
    Mask out(ir.h, ir.w);
    for (int y = 0; y < ir.h; y++)
        for (int x = 0; x < ir.w; x++) out.at(y, x) = closed.at(y + pad, x + pad);
    return out;
}

DustResult detect_dust(const Plane& ir, const DustParams& p) {
    DustResult res;
    res.film = film_area(ir, p.film_level);
    std::vector<float> vals;
    for (size_t i = 0; i < ir.size(); i++)
        if (res.film.v[i]) vals.push_back(ir.v[i]);
    if (vals.empty()) vals = ir.v;
    float med = median(vals);
    float floor = med * 1e-3f, logmed = std::log(med);
    Plane lf(ir.h, ir.w);
    // Outside the film, the film median, so the mount edge doesn't look like a deep mark.
    for (size_t i = 0; i < ir.size(); i++) lf.v[i] = res.film.v[i] ? std::log(std::max(ir.v[i], floor)) : logmed;
    Plane env = min_filter(max_filter(lf, p.window), p.window);  // closing = upper envelope
    env = box_mean(env, std::max(1, p.window / 4));               // soften the blocky closing
    Plane depth(ir.h, ir.w);
    for (size_t i = 0; i < depth.size(); i++) depth.v[i] = std::max(env.v[i], lf.v[i]) - lf.v[i];

    Mask inner = erode(res.film, p.edge_margin ? p.edge_margin : p.window);
    // Local noise: the depth of ordinary pixels is a one-sided noise distribution; its
    // median scales with the noise sigma (median of |N(0, s)| = 0.674 s).
    Mask quiet(ir.h, ir.w);
    for (size_t i = 0; i < quiet.size(); i++) quiet.v[i] = inner.v[i] && depth.v[i] < 0.3f;
    Plane noise = block_stat_map(depth, quiet, p.noise_block, [](std::vector<float>& v) { return float(median(v) / 0.674); },
                                 0.02f);
    Mask seeds(ir.h, ir.w), weak(ir.h, ir.w);
    for (size_t i = 0; i < depth.size(); i++) {
        double n = std::max(noise.v[i], 0.005f);
        seeds.v[i] = inner.v[i] && depth.v[i] > std::max(p.seed_min, p.seed_sigma * n);
        weak.v[i] = inner.v[i] && depth.v[i] > std::max(p.grow_min, p.grow_sigma * n);
    }
    res.mask = dilate(reconstruct(seeds, weak, 400), p.grow_px) & res.film;
    return res;
}

Image remove_dust(const Image& rgb, const Image& ir, const DustParams& p, DustResult* out) {
    if (rgb.h != ir.h || rgb.w != ir.w)
        throw std::runtime_error(strf("RGB %dx%d and IR %dx%d sizes differ", rgb.w, rgb.h, ir.w, ir.h));
    DustResult res = detect_dust(channel(ir, 0), p);
    Image cleaned = inpaint(rgb, res.mask, &res.film, 30);
    if (out) *out = std::move(res);
    return cleaned;
}

}  // namespace cs
