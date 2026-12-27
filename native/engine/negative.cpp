// SPDX-License-Identifier: GPL-2.0-only
#include "negative.hpp"

#include <algorithm>
#include <cmath>

#include "color.hpp"

namespace cs {

namespace {

// Film gamma (density per unit log exposure): colour negative film, and black-and-white
// negative film with typical development.
constexpr double FILM_GAMMA = 0.6, BW_GAMMA = 0.65;
// Clear colour-negative base rows: spread / level below BASE_UNIFORM (real: 0.03-0.06), and
// blue below BASE_ORANGE of red (real base 0.28; gate above 1). At least BASE_MIN_ROWS of
// them, or the base is taken from the brightest film instead.
constexpr double BASE_UNIFORM = 0.08, BASE_ORANGE = 0.8;
constexpr int BASE_MIN_ROWS = 10;
// Colour negative detection (real LS-40, 2026-12-12): the least dense film (brightest 1%)
// of 26 colour negatives had B/R 0.25-0.40 and G/R 0.48-0.64, slides B/R 1.00-1.07 and
// G/R 1.00-1.44. The brightest film is the test, not the average: a sunset slide is
// orange overall but its brightest parts are near white.
constexpr double DETECT_BR = 0.6, DETECT_GR = 0.75;
// Black-and-white negatives (real 2026-12-12), on linear data: a clear row's 10th
// percentile is at least CLEAR_FLAT of its 90th (real clear margins 0.75-0.80, picture rows
// 0.15-0.45; strip.hpp's 0.8 is on gamma-encoded data) and its level at least CLEAR_FRAC
// of the clearest film's. Median chroma below MONO_CHROMA: monochrome (real B&W
// ~0.03-0.05, colour 0.45 or more). Gate is at least GATE_FRAC x clear film (real ~2x).
constexpr double CLEAR_FLAT = 0.6, CLEAR_FRAC = 0.9, MONO_CHROMA = 0.12, GATE_FRAC = 1.25;

// H x W x 3 doubles (numpy float64 working copies).
struct A3 {
    int h = 0, w = 0;
    std::vector<double> v;
    double at(int y, int x, int c) const { return v[(size_t(y) * w + x) * 3 + size_t(c)]; }
};

A3 to_a3(const Image& img, int step) {
    A3 a;
    a.h = (img.h + step - 1) / step;
    a.w = (img.w + step - 1) / step;
    a.v.resize(size_t(a.h) * a.w * 3);
    for (int y = 0; y < a.h; y++)
        for (int x = 0; x < a.w; x++)
            for (int c = 0; c < 3; c++) a.v[(size_t(y) * a.w + x) * 3 + size_t(c)] = img.at(y * step, x * step, c);
    return a;
}

FImage to_fimage(const A3& a, double scale) {
    FImage f(a.h, a.w, 3);
    for (size_t i = 0; i < a.v.size(); i++) f.px[i] = float(a.v[i] * scale);
    return f;
}

double pct(std::vector<double> v, double q) { return percentile(v, q); }

// Per row: median and population std of each channel over the middle columns
// (W//10 .. W - W//10).
struct RowStats {
    std::vector<std::array<double, 3>> med, sd;
};

RowStats row_stats(const A3& a, bool with_sd) {
    int x0 = a.w / 10, x1 = a.w - a.w / 10;
    RowStats r;
    r.med.resize(size_t(a.h));
    if (with_sd) r.sd.resize(size_t(a.h));
    std::vector<double> t(size_t(std::max(0, x1 - x0)));
    for (int y = 0; y < a.h; y++)
        for (int c = 0; c < 3; c++) {
            double s = 0, s2 = 0;
            for (int x = x0; x < x1; x++) {
                double v = a.at(y, x, c);
                t[size_t(x - x0)] = v;
                s += v;
            }
            double n = double(x1 - x0), m = s / n;
            if (with_sd) {
                for (int x = x0; x < x1; x++) s2 += (a.at(y, x, c) - m) * (a.at(y, x, c) - m);
                r.sd[size_t(y)][size_t(c)] = std::sqrt(s2 / n);
            }
            std::vector<double> tt = t;
            r.med[size_t(y)][size_t(c)] = median(tt);
        }
    return r;
}

std::vector<bool> uniform_rows(const RowStats& r) {
    std::vector<bool> u(r.med.size());
    for (size_t y = 0; y < u.size(); y++) {
        double worst = 0;
        for (int c = 0; c < 3; c++) worst = std::max(worst, r.sd[y][size_t(c)] / std::max(r.med[y][size_t(c)], 1e-9));
        u[y] = worst < BASE_UNIFORM;
    }
    return u;
}

std::array<double, 3> median_rows(const RowStats& r, const std::vector<int>& rows) {
    std::array<double, 3> out{};
    std::vector<double> t;
    for (int c = 0; c < 3; c++) {
        t.clear();
        for (int y : rows) t.push_back(r.med[size_t(y)][size_t(c)]);
        out[size_t(c)] = median(t);
    }
    return out;
}

std::array<double, 3> pct_in(const A3& a, const Mask& win, double q) {
    std::array<double, 3> out{};
    std::vector<double> t;
    for (int c = 0; c < 3; c++) {
        t.clear();
        for (size_t i = 0; i < win.size(); i++)
            if (win.v[i]) t.push_back(a.v[i * 3 + size_t(c)]);
        out[size_t(c)] = percentile(t, q);
    }
    return out;
}

// Runs of consecutive flat rows at a steady level (within 10% of the run's median), at
// least 3 rows: clear film, gate, flat picture areas. Ramps aren't.
std::vector<std::vector<int>> plateaus(const std::vector<double>& p10, const std::vector<bool>& flat) {
    std::vector<std::vector<int>> out;
    int n = int(p10.size());
    for (int y = 0; y < n;) {
        if (!flat[size_t(y)]) {
            y++;
            continue;
        }
        std::vector<int> run;
        while (y < n && flat[size_t(y)]) run.push_back(y++);
        std::vector<double> t;
        for (int r : run) t.push_back(p10[size_t(r)]);
        double m = median(t);
        std::vector<int> steady;
        for (int r : run)
            if (std::fabs(p10[size_t(r)] - m) <= 0.1 * m) steady.push_back(r);
        if (steady.size() >= 3) out.push_back(steady);
    }
    return out;
}

// Rows of clear film right across: the bright plateau (B&W gaps, leader), not gate.
std::vector<int> clear_film_rows(const A3& a, double full = 65535.0) {
    int x0 = a.w / 10, x1 = a.w - a.w / 10, n = a.h;
    std::vector<double> p10(static_cast<size_t>(n)), p90(static_cast<size_t>(n)), t(size_t(std::max(0, x1 - x0)));
    std::vector<bool> flat(static_cast<size_t>(n));
    for (int y = 0; y < n; y++) {
        for (int x = x0; x < x1; x++) t[size_t(x - x0)] = (a.at(y, x, 0) + a.at(y, x, 1) + a.at(y, x, 2)) / 3.0;
        p10[size_t(y)] = pct(t, 10);
        p90[size_t(y)] = pct(t, 90);
        flat[size_t(y)] = p10[size_t(y)] >= CLEAR_FLAT * std::max(p90[size_t(y)], 1e-9);
    }
    auto plats = plateaus(p10, flat);
    std::vector<double> levels;
    std::vector<std::vector<int>> kept;
    for (auto& r : plats) {
        std::vector<double> v;
        for (int y : r) v.push_back(p10[size_t(y)]);
        double lv = median(v);
        // a plateau at the clipping limit is gate (exposed for the film, the gate clips, and
        // then is only ~1.4x clear film instead of ~2x)
        if (lv < 0.97 * full) {
            levels.push_back(lv);
            kept.push_back(r);
        }
    }
    if (kept.empty()) return {};
    // Clear film is at the frame's ends, stops at a sharp frame edge, and is the outermost film.
    // Sharp: within 3% of the height inwards the film is far denser (real: clear ~40,000,
    // picture 2,000-8,000). A bright, even band of sky on a black-and-white slide is neither.
    int reach = std::max(2, int(0.03 * n));
    std::vector<std::vector<int>> edge_plats;
    std::vector<double> edge_levels;
    for (size_t k = 0; k < kept.size(); k++) {
        auto& r = kept[k];
        double v = levels[k];
        int rmin = r.front(), rmax = r.back();
        bool at_start = rmin < 0.2 * n, at_end = rmax > 0.8 * n;
        int inner = at_start ? rmax + reach : rmin - reach;
        bool sharp = inner >= 0 && inner < n && p10[size_t(inner)] <= 0.6 * v;
        int o0 = at_start ? 0 : rmax + 1, o1 = at_start ? rmin : n;
        int not_bare = 0;
        for (int y = o0; y < o1; y++) {
            bool bare = flat[size_t(y)] || p90[size_t(y)] >= std::min(GATE_FRAC * v, 0.97 * full);
            not_bare += !bare;
        }
        bool outermost = o1 <= o0 || not_bare <= std::max(1.0, 0.02 * n);
        if ((at_start || at_end) && outermost && (sharp || v >= 0.97 * full)) {
            edge_plats.push_back(r);
            edge_levels.push_back(v);
        }
    }
    if (edge_plats.empty()) return {};
    double top = *std::max_element(edge_levels.begin(), edge_levels.end());
    std::vector<bool> bright(edge_levels.size());
    bool lower = false;
    for (size_t k = 0; k < bright.size(); k++) {
        bright[k] = edge_levels[k] >= 0.4 * top;  // flat dense picture areas are far darker
        lower |= bright[k] && edge_levels[k] < top / (GATE_FRAC * GATE_FRAC);
    }
    if (lower)  // gate: a bright plateau at least GATE_FRAC^2 above another bright one
        for (size_t k = 0; k < bright.size(); k++) bright[k] = bright[k] && edge_levels[k] < top / (GATE_FRAC * GATE_FRAC);
    double level = -1;
    for (size_t k = 0; k < bright.size(); k++)
        if (bright[k]) level = std::max(level, edge_levels[k]);
    std::vector<int> out;
    for (size_t k = 0; k < bright.size(); k++)
        if (bright[k] && edge_levels[k] >= CLEAR_FRAC * level) out.insert(out.end(), edge_plats[k].begin(), edge_plats[k].end());
    std::sort(out.begin(), out.end());
    return out;
}

// The film base's colour (raw scale) and the number of clear rows it came from.
std::array<double, 3> film_base(const A3& a, const Mask& win, bool orange, int* nrows) {
    RowStats r = row_stats(a, orange);
    std::vector<int> rows;
    if (!orange) {
        rows = clear_film_rows(a);
    } else {
        for (int y = 0; y < a.h; y++) {
            auto& m = r.med[size_t(y)];
            double worst = 0;
            for (int c = 0; c < 3; c++) worst = std::max(worst, r.sd[size_t(y)][size_t(c)] / std::max(m[size_t(c)], 1e-9));
            if (worst < BASE_UNIFORM && m[2] < BASE_ORANGE * m[0] && std::min({m[0], m[1], m[2]}) > 0) rows.push_back(y);
        }
    }
    if (int(rows.size()) >= BASE_MIN_ROWS) {
        *nrows = int(rows.size());
        return median_rows(r, rows);
    }
    *nrows = 0;
    return pct_in(a, win, 99.5);
}

// Median colourfulness of the window's pixels after scaling each channel by `ref`.
double chroma(const A3& a, const Mask& win, const std::array<double, 3>& ref) {
    std::vector<std::array<double, 3>> n;
    double mmax = 0;
    for (size_t i = 0; i < win.size(); i++) {
        if (!win.v[i]) continue;
        std::array<double, 3> p;
        for (int c = 0; c < 3; c++) p[size_t(c)] = a.v[i * 3 + size_t(c)] / std::max(ref[size_t(c)], 1e-9);
        n.push_back(p);
        mmax = std::max(mmax, (p[0] + p[1] + p[2]) / 3.0);
    }
    std::vector<double> ch;
    for (auto& p : n) {
        double m = (p[0] + p[1] + p[2]) / 3.0;
        if (!(m > 0.02 * mmax && m < 2.0)) continue;
        double sd = std::sqrt(((p[0] - m) * (p[0] - m) + (p[1] - m) * (p[1] - m) + (p[2] - m) * (p[2] - m)) / 3.0);
        ch.push_back(sd / std::max(m, 1e-9));
    }
    if (ch.size() < 100) return -1.0;
    return median(ch);
}

// Detection works on every step-th row and column: at least 700 along the short side (all
// of them if fewer).
int detect_step(const Image& rgb) { return std::max(1, std::min(rgb.h, rgb.w) / 700); }

double max_value(const A3& a) {
    double m = 0;
    for (double v : a.v) m = std::max(m, v);
    return m;
}

}  // namespace

const char* film_name(Film f) { return f == Film::Colour ? "colour" : f == Film::BW ? "bw" : "positive"; }

std::string NegativeResult::describe() const {
    std::string how = base_rows ? strf("%d clear-film rows", base_rows) : std::string("brightest film (no clear rows)");
    return strf("film base (%.0f, %.0f, %.0f) from ", base[0], base[1], base[2]) + how;
}

FImage invert_negative(const Image& rgb, bool mono, NegativeResult* res, double gamma) {
    if (gamma <= 0) gamma = mono ? BW_GAMMA : FILM_GAMMA;
    A3 a = to_a3(rgb, 1);
    double full = rgb.full();
    Mask win = film_window(to_fimage(a, 1.0 / full));
    int n = 0;
    auto base = film_base(a, win, !mono, &n);
    double floor = full / 65535.0;  // one 16-bit step: keeps log finite
    size_t px = size_t(a.h) * a.w;
    std::vector<double> pos(px * 3, 0.0);
    for (size_t i = 0; i < px; i++) {
        if (!win.v[i]) continue;
        if (mono) {
            double d = 0;
            for (int c = 0; c < 3; c++) d += std::log10(base[size_t(c)] / std::max(a.v[i * 3 + size_t(c)], floor));
            double p = std::pow(10.0, (d / 3.0) / gamma);
            for (int c = 0; c < 3; c++) pos[i * 3 + size_t(c)] = p;
        } else {
            for (int c = 0; c < 3; c++)
                pos[i * 3 + size_t(c)] = std::pow(base[size_t(c)] / std::max(a.v[i * 3 + size_t(c)], floor), 1.0 / gamma);
        }
    }
    std::array<double, 3> top{1, 1, 1};
    if (win.any()) {
        A3 p{a.h, a.w, std::move(pos)};
        top = pct_in(p, win, 99.9);
        pos = std::move(p.v);
    }
    FImage out(a.h, a.w, 3);
    for (size_t i = 0; i < px * 3; i++)
        out.px[i] = float(std::clamp(pos[i] / std::max(top[i % 3], 1e-12), 0.0, 1.0));
    if (res) {
        for (int c = 0; c < 3; c++) res->base[c] = base[size_t(c)];
        res->base_rows = n;
    }
    return out;
}

bool looks_negative(const Image& rgb, std::string* why) {
    int step = detect_step(rgb);
    A3 a = to_a3(rgb, step);
    double full = max_value(a);
    if (full == 0) full = 1;
    RowStats r = row_stats(a, true);
    auto uniform = uniform_rows(r);
    Mask win = film_window(to_fimage(a, 1.0 / full));
    std::vector<int> orange;
    for (int y = 0; y < a.h; y++) {
        auto& m = r.med[size_t(y)];
        if (uniform[size_t(y)] && m[2] < BASE_ORANGE * 0.6 * m[0] && m[0] > 0.05 * full) orange.push_back(y);
    }
    if (int(orange.size()) * step >= BASE_MIN_ROWS) {
        // Clear base is the least dense film on a negative: no picture pixel is clearly
        // brighter. A uniform orange sky on a sunset slide has a brighter sun.
        std::vector<double> pic;
        for (int y = 0; y < a.h; y++) {
            if (uniform[size_t(y)]) continue;
            for (int x = 0; x < a.w; x++)
                if (win.at(y, x)) pic.push_back(a.at(y, x, 0) + a.at(y, x, 1) + a.at(y, x, 2));
        }
        double top = pic.size() > 100 ? percentile(pic, 99) : 0.0;
        std::vector<double> lv;
        for (int y : orange) lv.push_back(r.med[size_t(y)][0] + r.med[size_t(y)][1] + r.med[size_t(y)][2]);
        if (median(lv) >= 0.9 * top) {
            if (why) *why = strf("%d rows of orange clear film", int(orange.size()) * step);
            return true;
        }
    }
    // empty gate (and clear film) fills whole rows
    std::vector<std::array<double, 3>> px;
    for (int y = 0; y < a.h; y++) {
        if (uniform[size_t(y)]) continue;
        for (int x = 0; x < a.w; x++)
            if (win.at(y, x)) px.push_back({a.at(y, x, 0), a.at(y, x, 1), a.at(y, x, 2)});
    }
    if (px.size() < 100) {
        if (why) *why = "too little film to tell";
        return false;
    }
    std::vector<double> sm;
    for (auto& p : px) sm.push_back(p[0] + p[1] + p[2]);
    std::vector<double> t = sm;
    double cut = percentile(t, 99);
    std::vector<double> br, gr;
    for (size_t i = 0; i < px.size(); i++)
        if (sm[i] >= cut) {
            br.push_back(px[i][2] / std::max(px[i][0], 1e-9));
            gr.push_back(px[i][1] / std::max(px[i][0], 1e-9));
        }
    double b = median(br), g = median(gr);
    if (why) *why = strf("least dense film B/R %.2f, G/R %.2f", b, g);
    return b < DETECT_BR && g < DETECT_GR;
}

Film film_type(const Image& rgb, std::string* why) {
    std::string w;
    if (looks_negative(rgb, &w)) {
        if (why) *why = w;
        return Film::Colour;
    }
    if (why) *why = w;
    int step = detect_step(rgb);
    A3 a = to_a3(rgb, step);
    std::vector<int> rows = clear_film_rows(a);
    if (int(rows.size()) * step < BASE_MIN_ROWS) return Film::Positive;
    RowStats r = row_stats(a, false);
    auto base = median_rows(r, rows);
    double mx = std::max(max_value(a), 1.0);
    Mask win = film_window(to_fimage(a, 1.0 / mx));
    // Clear base is the least dense film: nothing in the picture is clearly brighter (a
    // flat band of sunset sky on a slide has a brighter sun). Gate rows are left out.
    int x0 = a.w / 10, x1 = a.w - a.w / 10;
    std::vector<double> t(size_t(std::max(0, x1 - x0)));
    std::vector<bool> gate(static_cast<size_t>(a.h)), is_row(static_cast<size_t>(a.h));
    double base_sum = base[0] + base[1] + base[2];
    for (int y = 0; y < a.h; y++) {
        for (int x = x0; x < x1; x++) t[size_t(x - x0)] = a.at(y, x, 0) + a.at(y, x, 1) + a.at(y, x, 2);
        // gate in any part of the row (the strip's end isn't straight); clipped gate too
        gate[size_t(y)] = pct(t, 90) >= std::min(GATE_FRAC * base_sum, 0.97 * 3 * 65535.0);
    }
    for (int y : rows) is_row[size_t(y)] = true;
    std::vector<double> lum, clear;
    for (int y = 0; y < a.h; y++) {
        if (is_row[size_t(y)] || gate[size_t(y)]) continue;
        for (int x = 0; x < a.w; x++)
            if (win.at(y, x)) lum.push_back(a.at(y, x, 0) + a.at(y, x, 1) + a.at(y, x, 2));
    }
    for (int y : rows)
        for (int x = x0; x < x1; x++) clear.push_back(a.at(y, x, 0) + a.at(y, x, 1) + a.at(y, x, 2));
    double clear_top = percentile(clear, 99);  // same lamp falloff
    if (lum.size() > 100 && percentile(lum, 99) > 1.1 * clear_top) return Film::Positive;
    double c = chroma(a, win, base);
    if (c >= 0 && c < MONO_CHROMA) {
        if (why) *why = strf("%d rows of clear film, neutral picture (chroma %.3f)", int(rows.size()) * step, c);
        return Film::BW;
    }
    return Film::Positive;
}

}  // namespace cs
