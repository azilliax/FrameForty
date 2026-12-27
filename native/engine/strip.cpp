// SPDX-License-Identifier: GPL-2.0-only
#include "strip.hpp"

#include <algorithm>
#include <cmath>
#include <future>
#include <thread>

#include "filters.hpp"

namespace cs {

using namespace strip;

namespace {

int floor_div(int a, int b) { return a / b - ((a % b != 0) && ((a < 0) != (b < 0)) ? 1 : 0); }  // Python a // b
int ceil_div(int a, int b) { return -floor_div(-a, b); }                                            // -(-a // b)

// Rows x middle-80%-columns grey values (mean over the colour channels), as doubles.
struct Grid {
    int h = 0, w = 0;
    std::vector<double> v;
    double at(int y, int x) const { return v[size_t(y) * w + x]; }
};

Grid gray(const Image& img) {
    int x0 = img.w / 10, x1 = img.w - img.w / 10;
    Grid g;
    g.h = img.h;
    g.w = std::max(0, x1 - x0);
    g.v.resize(size_t(g.h) * g.w);
    int nc = std::min(img.c, 3);
    for (int y = 0; y < img.h; y++)
        for (int x = x0; x < x1; x++) {
            double s = 0;
            for (int c = 0; c < nc; c++) s += img.at(y, x, c);
            g.v[size_t(y) * g.w + (x - x0)] = s / nc;
        }
    return g;
}

std::vector<double> row_pct(const Image& img8, double q) {
    Grid g = gray(img8);
    std::vector<double> out(static_cast<size_t>(g.h)), t;
    for (int y = 0; y < g.h; y++) {
        t.assign(g.v.begin() + long(y) * g.w, g.v.begin() + long(y + 1) * g.w);
        out[size_t(y)] = percentile(t, q);
    }
    return out;
}

std::vector<double> row_mean(const Image& img8) {
    Grid g = gray(img8);  // mean over channels then columns = mean over both
    std::vector<double> m(static_cast<size_t>(g.h), 0.0);
    for (int y = 0; y < g.h; y++) {
        double s = 0;
        for (int x = 0; x < g.w; x++) s += g.at(y, x);
        m[size_t(y)] = s / g.w;
    }
    return m;
}

// Brightness (mean 8-bit level) of the empty gate: the brightest uniform row of window 1.
double gate_level_of(const Image& img8) {
    auto m = row_mean(img8);
    auto u = uniform_rows(img8);
    double best = -1;
    for (size_t y = 0; y < u.size(); y++)
        if (u[y]) best = std::max(best, m[y]);
    return best >= 0 ? best : 0.9 * 255;
}

// Rows that are empty gate: uniform and as bright as the gate.
std::vector<bool> gate_rows(const Image& img8, double level) {
    auto u = uniform_rows(img8);
    auto m = row_mean(img8);
    for (size_t y = 0; y < u.size(); y++) u[y] = u[y] && m[y] >= GATE_LEVEL * level;
    return u;
}

// Brightness (row 10th percentile, 8-bit) of the clearest film that isn't gate.
double clear_level(const std::vector<Image>& images, double gate) {
    std::vector<double> p;
    for (auto& im : images)
        for (double v : row_pct(im, 10))
            if (v < GATE_LEVEL * gate) p.push_back(v);
    return p.empty() ? 0.0 : percentile(p, 99.5);
}

// Rows of clear film right across (black-and-white gaps and leader): bright, flat, not gate.
std::vector<bool> clear_rows(const Image& img8, double level, double gate) {
    auto p10 = row_pct(img8, 10), p90 = row_pct(img8, 90);
    std::vector<bool> out(p10.size());
    for (size_t y = 0; y < out.size(); y++)
        out[y] = p10[y] >= CLEAR_FRAC * level && p10[y] >= CLEAR_FLAT * p90[y] && p10[y] < GATE_LEVEL * gate;
    return out;
}

// The lamp's colour as seen through the empty gate (8-bit), from window 1's brightest rows.
std::array<double, 3> gate_colour(const Image& img8) {
    auto m = row_mean(img8);
    double mx = *std::max_element(m.begin(), m.end());
    int x0 = img8.w / 10, x1 = img8.w - img8.w / 10;
    std::array<double, 3> s{0, 0, 0};
    double n = 0;
    for (int y = 0; y < img8.h; y++) {
        if (m[size_t(y)] < 0.97 * mx) continue;
        for (int x = x0; x < x1; x++) {
            for (int c = 0; c < 3; c++) s[size_t(c)] += img8.at(y, x, c);
            n++;
        }
    }
    for (double& v : s) v /= std::max(n, 1.0);
    return s;
}

// Whether the film is black and white: (decision, median chroma against the lamp). Pixels
// are taken back to linear light (gamma 2.2) and divided by the gate's colour, so the
// lamp's own tint doesn't count as chroma.
std::pair<bool, double> monochrome(const std::vector<Image>& images, const std::array<double, 3>& gate_rgb) {
    double gl[3];
    for (int c = 0; c < 3; c++) gl[c] = std::pow(std::max(gate_rgb[size_t(c)], 1.0) / 255.0, 2.2);
    std::vector<double> vals;
    for (auto& im : images) {
        int x0 = im.w / 10, x1 = im.w - im.w / 10;
        std::vector<double> these;
        for (int y = 0; y < im.h; y++)
            for (int x = x0; x < x1; x++) {
                double l[3];
                for (int c = 0; c < 3; c++) l[c] = std::pow(im.at(y, x, c) / 255.0, 2.2) / gl[c];
                double m = (l[0] + l[1] + l[2]) / 3.0;
                if (!(m > 0.02 && m < 0.9)) continue;  // film, not gate or opaque
                double sd = std::sqrt(((l[0] - m) * (l[0] - m) + (l[1] - m) * (l[1] - m) + (l[2] - m) * (l[2] - m)) / 3.0);
                these.push_back(sd / std::max(m, 1e-6));
            }
        if (these.size() > 100) vals.insert(vals.end(), these.begin(), these.end());
    }
    if (vals.empty()) return {false, -1.0};
    double c = median(vals);
    return {c < MONO_CHROMA, c};
}

// Normalised correlation of `rows` rows of A from a0 with as many of B from b0.
double ncc_rows(const Grid& A, int a0, const Grid& B, int b0, int rows) {
    size_t n = size_t(rows) * A.w;
    const double* a = &A.v[size_t(a0) * A.w];
    const double* b = &B.v[size_t(b0) * B.w];
    double ma = 0, mb = 0;
    for (size_t i = 0; i < n; i++) {
        ma += a[i];
        mb += b[i];
    }
    ma /= double(n);
    mb /= double(n);
    double sab = 0, saa = 0, sbb = 0;
    for (size_t i = 0; i < n; i++) {
        double x = a[i] - ma, y = b[i] - mb;
        sab += x * y;
        saa += x * x;
        sbb += y * y;
    }
    double den = std::sqrt(saa * sbb);
    return den > 0 ? sab / den : 0.0;
}

// Window 1 / 2 overlap from the survey images: (units, correlation); score -1 if one window.
std::pair<int, double> survey_overlap(const std::vector<Image>& images, int pitch, double unit_mm) {
    if (images.size() < 2) return {0, -1.0};
    double rows_mm = pitch * unit_mm;
    auto [o, score] = find_overlap(images[0], images[1], int(MIN_OVERLAP_MM / rows_mm), images[0].h / 2);
    if (score >= OVERLAP_MIN_SCORE)
        logf(Level::Info, "window 1 overlaps window 2 by %d rows (%.1f mm, correlation %.3f)", o, o * rows_mm, score);
    return {o * pitch, score};
}

// Band-passed log brightness: fine detail (grain, edges) for registration. Log makes it
// independent of gain, and subtracting a local mean (3x3 box minus 17x17 box) removes the
// brightness gradient of the darkened rows past a window's end.
struct Detail {
    int h = 0, w = 0;
    std::vector<double> v;
    double at(int y, int x) const { return v[size_t(y) * w + x]; }
};

// Mean over a (2k+1)^2 box with the image's edge values repeated.
std::vector<double> box_edge(const std::vector<double>& z, int h, int w, int k) {
    std::vector<double> tmp(z.size()), out(z.size());
    std::vector<double> pre(static_cast<size_t>(w + 2 * k + 1));
    for (int y = 0; y < h; y++) {
        pre[0] = 0;
        for (int i = 0; i < w + 2 * k; i++) pre[size_t(i + 1)] = pre[size_t(i)] + z[size_t(y) * w + std::clamp(i - k, 0, w - 1)];
        for (int x = 0; x < w; x++) tmp[size_t(y) * w + x] = pre[size_t(x + 2 * k + 1)] - pre[size_t(x)];
    }
    std::vector<double> col(static_cast<size_t>(h + 2 * k + 1));
    double norm = 1.0 / ((2.0 * k + 1) * (2.0 * k + 1));
    for (int x = 0; x < w; x++) {
        col[0] = 0;
        for (int i = 0; i < h + 2 * k; i++) col[size_t(i + 1)] = col[size_t(i)] + tmp[size_t(std::clamp(i - k, 0, h - 1)) * w + x];
        for (int y = 0; y < h; y++) out[size_t(y) * w + x] = (col[size_t(y + 2 * k + 1)] - col[size_t(y)]) * norm;
    }
    return out;
}

Detail detail_of(const Image& img, int rows = -1) {
    int h = rows < 0 ? img.h : std::min(rows, img.h), w = img.w;
    double eps = img.full() / 1000.0;
    std::vector<double> g(static_cast<size_t>(h) * w);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            g[size_t(y) * w + x] = std::log((double(img.at(y, x, 0)) + img.at(y, x, 1) + img.at(y, x, 2)) / 3.0 + eps);
    auto b1 = box_edge(g, h, w, 1), b8 = box_edge(g, h, w, 8);
    Detail d{h, w, std::vector<double>(g.size())};
    for (size_t i = 0; i < g.size(); i++) d.v[i] = b1[i] - b8[i];
    return d;
}

// Whether a block has detail both along and across its rows (grain or picture), not
// only a straight edge across the film (which matches any other such edge). Real: grain
// blocks 1.0-1.3 (across / down), grain with a picture edge 0.25, a straight edge 0.01.
bool isotropic(const Image& img, double ratio = 0.1) {
    Detail d = detail_of(img);
    double across = 0, down = 0;
    for (int y = 0; y < d.h; y++)
        for (int x = 0; x + 1 < d.w; x++) across += (d.at(y, x + 1) - d.at(y, x)) * (d.at(y, x + 1) - d.at(y, x));
    for (int y = 0; y + 1 < d.h; y++)
        for (int x = 0; x < d.w; x++) down += (d.at(y + 1, x) - d.at(y, x)) * (d.at(y + 1, x) - d.at(y, x));
    across /= double(d.h) * (d.w - 1);
    down /= double(d.h - 1) * d.w;
    return across >= ratio * down && down >= ratio * across;
}

Image crop(const Image& img, int y0, int y1, int x0, int x1) {
    Image o(y1 - y0, x1 - x0, img.c, img.bits);
    for (int y = y0; y < y1; y++)
        std::copy(&img.px[(size_t(y) * img.w + x0) * img.c], &img.px[(size_t(y) * img.w + x1) * img.c],
                  &o.px[size_t(y - y0) * o.w * o.c]);
    return o;
}

// How far window k's start lies before window k-1's end, on film grain at full resolution
// (negative: it starts after that end). Scans the last OVERLAP12_MAX units of window k-1
// (plus LAST_WINDOW_LIMIT past its end, which it still captures) and window k's first
// rows, and looks for blocks of window k in window k-1; the best isotropic block wins.
struct Located {
    int units = 0, dx = 0;
    double score = -1.0;
};

Located measure_overlap(Coolscan& cs, const ScanSettings& s0, int k, const Progress& progress) {
    const DeviceInfo& i = cs.info;
    int H = i.boundaryy, ext = LAST_WINDOW_LIMIT;
    ScanSettings full = s0;
    full.preview = false;
    full.resolution = i.resx_max;
    full.depth = i.maxbits;
    full.frame = k - 1;
    full.ymin = H - OVERLAP12_MAX;
    full.ymax = H - 1 + ext;
    full.autofocus = false;
    ScanSettings w2 = full;
    w2.frame = k;
    w2.ymin.reset();
    w2.ymax.reset();
    Geometry g2 = cs.geometry(w2);
    cs.autofocus(g2.focusx, g2.focusy);
    full.focus = cs.focus;
    Geometry g;
    Image a = read_scan(cs, full, &g, progress);
    ScanSettings sb = full;
    sb.frame = k;
    sb.ymin = 0;
    sb.ymax = 3 * FINE_BLOCK * g.pitchy - 1;
    Image b = read_scan(cs, sb, nullptr, progress);
    int W = a.w, c0 = std::max(0, (W - FINE_COLUMNS) / 2), c1 = std::min(W, c0 + FINE_COLUMNS);
    a = crop(a, 0, a.h, c0, c1);
    b = crop(b, 0, b.h, c0, c1);
    int xs = ceil_div(SIDEWAYS_TOLERANCE, g.pitchx) + 1;
    int n = a.h;
    Located best;
    for (int s = 0; s + FINE_BLOCK <= b.h; s += FINE_BLOCK) {
        Image blk = crop(b, s, s + FINE_BLOCK, 0, b.w);
        int lo = FINE_BLOCK, hi = n;
        Registration r = register_parts(a, blk, (lo + hi) / 2 + 1, (hi - lo) / 2, xs);
        // block row 0 is window k-1 row (H + ext) - overlap*pitch, = window k row s
        int units = H + ext - r.overlap * g.pitchy - s * g.pitchy;
        units = H - units;  // window k row 0 lies `units` before window k-1's end
        if (std::abs(r.dx) < xs && isotropic(blk) && r.score > best.score) best = {units, r.dx, r.score};
    }
    return best;
}

}  // namespace

// ---------------------------------------------------------------- layout

const SurveyWindow* Layout::window(int k) const {
    for (auto& w : windows)
        if (w.index == k) return &w;
    return nullptr;
}

int Layout::window_start(int k) const {
    auto it = starts.find(k);
    if (it != starts.end()) return it->second;
    if (k == 1) return 0;
    if (k == 2) return window_height - overlap12;
    return window_start(k - 1) + window_height - WINDOW_OVERLAP;
}

std::vector<bool> uniform_rows(const Image& img8, double std_limit) {
    Grid g = gray(img8);
    std::vector<bool> u(static_cast<size_t>(g.h));
    for (int y = 0; y < g.h; y++) {
        double s = 0, s2 = 0;
        for (int x = 0; x < g.w; x++) s += g.at(y, x);
        double m = s / g.w;
        for (int x = 0; x < g.w; x++) s2 += (g.at(y, x) - m) * (g.at(y, x) - m);
        u[size_t(y)] = std::sqrt(s2 / g.w) < std_limit;
    }
    return u;
}

std::vector<std::pair<int, int>> runs(const std::vector<bool>& mask) {
    std::vector<std::pair<int, int>> out;
    int n = int(mask.size());
    for (int i = 0; i < n;) {
        if (!mask[size_t(i)]) {
            i++;
            continue;
        }
        int a = i;
        while (i < n && mask[size_t(i)]) i++;
        out.push_back({a, i});
    }
    return out;
}

std::pair<int, double> find_overlap(const Image& above, const Image& below, int min_rows, int max_rows) {
    Grid A = gray(above), B = gray(below);
    std::pair<int, double> best{0, -1.0};
    for (int o = std::max(1, min_rows); o <= std::min({max_rows, A.h, B.h}); o++) {
        double s = ncc_rows(A, A.h - o, B, 0, o);
        if (s > best.second) best = {o, s};
    }
    return best;
}

Layout analyse(const std::vector<Image>& images, int window_height, int pitch, double unit_mm,
               std::optional<int> overlap12, bool overlap12_known, const std::map<int, int>& starts,
               const std::set<int>& unlocated, std::optional<bool> mono) {
    if (!overlap12) {
        auto [o, score] = survey_overlap(images, pitch, unit_mm);
        overlap12 = o;
        if (score < OVERLAP_MIN_SCORE) {
            overlap12 = 0;
            overlap12_known = images.size() < 2;
            if (images.size() >= 2)
                logf(Level::Warning, "no overlap found between windows 1 and 2 (best correlation %.3f); "
                     "joining them end to end", score);
        }
    }
    Layout lay;
    lay.window_height = window_height;
    lay.overlap12 = *overlap12;
    lay.overlap12_known = overlap12_known;
    lay.starts = starts;
    lay.unlocated = unlocated;
    for (size_t k = 0; k < images.size(); k++) {
        SurveyWindow w;
        w.index = int(k) + 1;
        w.start = lay.window_start(w.index);
        w.pitch = pitch;
        w.image = images[k];
        lay.windows.push_back(std::move(w));
    }
    if (!mono) mono = monochrome(images, gate_colour(images[0])).first;
    lay.monochrome = *mono;
    double gate = 0, level = 0;
    if (*mono) {
        gate = gate_level_of(images[0]);
        level = clear_level(images, gate);
    }
    // One row flag per survey row along the strip; where windows overlap, the later window wins.
    std::vector<int> pos;
    std::vector<bool> flag;
    for (auto& w : lay.windows) {
        auto u = uniform_rows(w.image);
        if (*mono) {
            auto c = clear_rows(w.image, level, gate);
            for (size_t y = 0; y < u.size(); y++) u[y] = u[y] || c[y];
        }
        for (size_t r = 0; r < u.size(); r++) {
            int p = w.start + int(r) * pitch;
            if (!pos.empty() && p < pos.back() + pitch)
                while (!pos.empty() && pos.back() >= p) {
                    pos.pop_back();
                    flag.pop_back();
                }
            pos.push_back(p);
            flag.push_back(u[r]);
        }
    }
    // Close short uniform runs inside a picture, then take long non-uniform runs as pictures.
    int min_gap = std::max(1, int(std::nearbyint(MIN_GAP_MM / (pitch * unit_mm))));
    std::vector<bool> content(flag.size());
    for (size_t i = 0; i < flag.size(); i++) content[i] = !flag[i];
    for (auto [a, b] : runs(flag))
        if (b - a < min_gap && a > 0 && b < int(flag.size()))
            for (int i = a; i < b; i++) content[size_t(i)] = true;
    int n = 0;
    for (auto [a, b] : runs(content)) {
        double length_mm = (b - a) * pitch * unit_mm;
        if (length_mm < MIN_PICTURE_MM) continue;
        Picture pic{++n, pos[size_t(a)], pos[size_t(b - 1)] + pitch};
        if (length_mm > LONG_PICTURE_MM)
            logf(Level::Warning, "picture %d is %.1f mm long: possibly two pictures with no visible gap", n, length_mm);
        if (!lay.overlap12_known && pic.start < window_height && window_height < pic.end)
            logf(Level::Warning, "picture %d spans windows 1 and 2, whose overlap couldn't be measured: its join "
                 "there may be off and the picture a little too long or short", n);
        lay.pictures.push_back(pic);
    }
    return lay;
}

// ---------------------------------------------------------------- planning

std::pair<int, int> metering_rows(const Layout& lay, const Picture& pic, const Part& part) {
    int pitch = lay.windows.empty() ? 10 : lay.windows[0].pitch;
    int edge = 2 * pitch;
    int lo = part.ymin, hi = std::min(part.ymax, lay.window_height - 1);
    const SurveyWindow* w = lay.window(part.window);
    if (w && lay.gate_level) {
        // rows with gate in any part: the strip's end isn't cut straight (real 2026-12-12:
        // metered on such rows, a frame got half the exposure it needed)
        auto g = gate_rows(w->image, lay.gate_level);
        auto p90 = row_pct(w->image, 90);
        for (size_t y = 0; y < g.size(); y++) g[y] = g[y] || p90[y] >= GATE_LEVEL * lay.gate_level;
        int n = int(g.size());
        auto at = [&](int y) { return bool(g[size_t(std::clamp(floor_div(y, pitch), 0, n - 1))]); };
        if (at(lo)) {
            while (lo <= hi && at(lo)) lo += pitch;
            lo += edge;
        }
        if (at(hi)) {
            while (hi >= lo && at(hi)) hi -= pitch;
            hi -= edge;
        }
    }
    if (hi - lo < 4 * edge) {  // hardly anything left: the picture alone
        int ws = lay.window_start(part.window);
        lo = std::max(part.ymin, pic.start - ws + edge);
        hi = std::min({part.ymax, pic.end - ws - 1 - edge, lay.window_height - 1});
    }
    return {lo, hi};
}

std::vector<Part> plan(const Layout& lay, const Picture& pic, int margin, int register_rows, int pitch) {
    int a = pic.start - margin, b = pic.end + margin;
    std::vector<Part> parts;
    int covered = a;
    // Only windows the survey found film in: past them the scanner reports no film.
    std::optional<int> last_film;
    for (auto& w : lay.windows) last_film = std::max(last_film.value_or(w.index), w.index);
    for (int k = 1;; k++) {
        int ws = lay.window_start(k);
        if (ws >= b || (last_film && k > *last_film)) break;
        int we = ws + lay.window_height;
        if (parts.empty() && lay.window_start(k + 1) <= a && (!last_film || k + 1 <= *last_film))
            continue;  // the next window holds the picture's start too: no sliver here
        int lo = std::max({a, ws, covered}), hi = std::min(b, we);
        if (hi > lo) {
            bool reg = !parts.empty() && ws < covered;
            int tol = 0;
            if (reg) {
                lo = std::max(ws, covered - register_rows);
                tol = lay.windows.empty() ? 20 : 2 * lay.windows[0].pitch;  // survey accuracy
            }
            // a whole number of rows before the window's end, so the rows on both sides of an
            // end-to-end join are on one grid
            if (hi == we && pitch > 1) lo = std::max(ws, hi - ceil_div(hi - lo, pitch) * pitch);
            Part p;
            p.window = k;
            p.ymin = lo - ws;
            p.ymax = hi - ws - 1;
            p.start = lo;
            p.reg = reg;
            p.tolerance = tol;
            parts.push_back(p);
            covered = hi;
        }
    }
    if (parts.empty()) throw std::runtime_error(strf("picture %d is outside the scanned windows", pic.number));
    // A part that runs to its window's end is extended so the join has an overlap to register on
    // (windows 3, ... overlap by only ~WINDOW_OVERLAP units on their own).
    for (size_t j = 0; j + 1 < parts.size(); j++)
        if (parts[j].ymax == lay.window_height - 1) {
            parts[j].ymax += END_EXTENSION;
            parts[j + 1].reg = true;
            parts[j + 1].tolerance = std::max(parts[j + 1].tolerance, EXTENSION_TOLERANCE);
        }
    int end = lay.window_start(parts.back().window) + parts.back().ymax + 1;
    if (b > end && last_film && parts.back().window == *last_film && parts.back().ymax == lay.window_height - 1) {
        // the picture runs past the last window with film: keep what that window captures
        Part& p = parts.back();
        p.ymax = lay.window_height - 1 + LAST_WINDOW_LIMIT;
        p.cut_end = std::max(0, b - (end + LAST_WINDOW_LIMIT));
        // The survey only sees up to the window's end: a picture that reaches it may go on.
        int pitch_s = lay.windows.empty() ? 10 : lay.windows.back().pitch;
        p.open_end = pic.end >= end - 2 * pitch_s;
        return parts;
    }
    // The last window couldn't be located: stop LAST_WINDOW_LIMIT units past the previous
    // window's end instead of joining it on at a guessed position.
    if (parts.size() > 1 && lay.unlocated.count(parts.back().window) &&
        parts[parts.size() - 2].ymax >= lay.window_height - 1) {
        Part& prev = parts[parts.size() - 2];
        prev.ymax = lay.window_height - 1 + LAST_WINDOW_LIMIT;
        int prev_end = lay.window_start(prev.window) + prev.ymax + 1;
        prev.cut_end = std::max(0, b - prev_end);
        parts.pop_back();
    }
    return parts;
}

// ---------------------------------------------------------------- registration and joining

Registration register_parts(const Image& prev, const Image& next, int pred, int search, int xsearch) {
    // A fixed-size block from the start of `next` is slid along `prev`: correlating
    // overlaps of different lengths would favour short ones.
    int block = std::min(pred - search, next.h);
    if (block < 3) return {pred, 0, -1.0};
    Detail a = detail_of(prev), b = detail_of(next, block);
    int W = next.w;
    int m = xsearch + std::max(4, W / 10);  // ignore the film edges, keep every shift inside the image
    int cw = W - 2 * m;
    if (cw <= 0) return {pred, 0, -1.0};
    // the reference block, mean removed
    std::vector<double> ref(static_cast<size_t>(block) * cw);
    double rm = 0;
    for (int y = 0; y < block; y++)
        for (int x = 0; x < cw; x++) rm += ref[size_t(y) * cw + x] = b.at(y, m + x);
    rm /= double(ref.size());
    double rn = 0;
    for (double& v : ref) {
        v -= rm;
        rn += v * v;
    }
    rn = std::sqrt(rn);
    // No detail at all (flat clear film in the simulator; real film has grain ~1e-2):
    // correlating rounding noise would give a "match" and a false sideways shift.
    if (rn <= FLAT_DETAIL * std::sqrt(double(ref.size()))) return {pred, 0, 0.0};
    int c0 = std::max(block, pred - search), c1 = std::min(pred + search, prev.h);
    if (c1 < c0) return {pred, 0, -1.0};
    int nd = 2 * xsearch + 1, nc = c1 - c0 + 1;
    std::vector<double> scores(static_cast<size_t>(nc) * nd, 0.0);
    auto work = [&](int from, int to) {
        double n = double(ref.size());
        for (int ci = from; ci < to; ci++) {
            int t = prev.h - (c0 + ci);
            for (int di = 0; di < nd; di++) {
                int dx = di - xsearch;
                double swr = 0, sw = 0, sww = 0;
                for (int y = 0; y < block; y++) {
                    const double* row = &a.v[size_t(t + y) * a.w + (m + dx)];
                    const double* rr = &ref[size_t(y) * cw];
                    for (int x = 0; x < cw; x++) {
                        double v = row[x];
                        swr += v * rr[x];
                        sw += v;
                        sww += v * v;
                    }
                }
                double var = sww - sw * sw / n;
                double d = std::sqrt(std::max(var, 0.0)) * rn;
                scores[size_t(ci) * nd + di] = d > 0 ? swr / d : 0.0;  // (ref has mean 0)
            }
        }
    };
    unsigned nt = std::max(1u, std::min(std::thread::hardware_concurrency(), unsigned(nc)));
    std::vector<std::future<void>> jobs;
    for (unsigned t = 0; t < nt; t++) {
        int from = int(int64_t(nc) * t / nt), to = int(int64_t(nc) * (t + 1) / nt);
        jobs.push_back(std::async(std::launch::async, work, from, to));
    }
    for (auto& j : jobs) j.get();
    Registration best{pred, 0, -1.0};
    for (int ci = 0; ci < nc; ci++)
        for (int di = 0; di < nd; di++)
            if (scores[size_t(ci) * nd + di] > best.score) best = {c0 + ci, di - xsearch, scores[size_t(ci) * nd + di]};
    return best;
}

// Past what its slot captures, the real scanner repeats the last line (with fresh noise).
// Smear rows match the last row in mean brightness (within 0.3%) and in detail along the
// row (high-passed correlation 0.9 or more); at least 4 rows count as smear.
int smear_start(const Image& img, int first) {
    int x0 = img.w / 10, x1 = img.w - img.w / 10, n = x1 - x0;
    auto rowv = [&](int y) {
        std::vector<double> r(static_cast<size_t>(n));
        for (int x = x0; x < x1; x++) r[size_t(x - x0)] = (double(img.at(y, x, 0)) + img.at(y, x, 1) + img.at(y, x, 2)) / 3.0;
        return r;
    };
    auto hp = [&](const std::vector<double>& r) {  // r - convolve(r, ones(15)/15, "same")
        std::vector<double> d(r.size());
        for (int i = 0; i < n; i++) {
            double s = 0;
            for (int t = std::max(0, i - 7); t <= std::min(n - 1, i + 7); t++) s += r[size_t(t)];
            d[size_t(i)] = r[size_t(i)] - s / 15.0;
        }
        return d;
    };
    auto mean = [](const std::vector<double>& v) {
        double s = 0;
        for (double x : v) s += x;
        return s / double(v.size());
    };
    auto last = rowv(img.h - 1);
    double lm = mean(last);
    auto dl = hp(last);
    double nl = 0;
    for (double v : dl) nl += v * v;
    nl = std::sqrt(nl);
    int r = img.h;
    while (r - 1 > first) {
        auto row = rowv(r - 2);
        auto d = hp(row);
        double nd = 0, dot = 0;
        for (size_t i = 0; i < d.size(); i++) {
            nd += d[i] * d[i];
            dot += d[i] * dl[i];
        }
        nd = std::sqrt(nd);
        double corr = nd * nl > 0 ? dot / (nd * nl) : 1.0;
        if (std::fabs(mean(row) - lm) > 0.003 * std::max(lm, 1e-9) || corr < 0.9) break;
        r--;
    }
    r--;
    return img.h - r >= 4 ? r : img.h;
}

Image join(std::vector<std::pair<Part, Image>> pieces, int pitch, int window_height, int pitch_x, JoinInfo* info) {
    if (!pitch_x) pitch_x = pitch;
    for (auto& [part, img] : pieces) {
        int nominal = std::max(1, ceil_div(window_height - part.ymin, pitch));
        int n = smear_start(img, nominal);
        if (n < img.h) {
            logf(Level::Warning, "window %d repeats its last line from %d units past its end; dropping %d row(s)",
                 part.window, part.ymin + n * pitch - window_height, img.h - n);
            img = crop(img, 0, n, 0, img.w);
        }
    }
    size_t np = pieces.size();
    std::vector<std::pair<int, int>> used;
    for (auto& pc : pieces) used.push_back({0, pc.second.h});
    std::vector<int> offs{0};
    struct Gain {
        size_t part;
        int first;
        std::vector<double> rate;
        int ymin;
    };
    std::vector<Gain> gains;
    int end = pieces[0].first.start + pieces[0].second.h * pitch;
    int C = pieces[0].second.c;
    for (size_t j = 1; j < np; j++) {
        const Part& part = pieces[j].first;
        const Image& img = pieces[j].second;
        const Part& prev_part = pieces[j - 1].first;
        const Image& prev = pieces[j - 1].second;
        int o = 0, dx = 0;
        if (part.reg) {
            int pred = int(std::nearbyint(double(end - part.start) / pitch));  // predicted overlap in rows
            int search = ceil_div(part.tolerance, pitch) + 1;
            int xsearch = ceil_div(SIDEWAYS_TOLERANCE, pitch_x) + 1;
            Registration r = register_parts(prev, img, pred, search, xsearch);
            o = r.overlap;
            dx = r.dx;
            if (r.score < 0) {
                o = pred;
                dx = 0;
                logf(Level::Info, "join at window %d: overlap too small to register at this resolution; "
                     "using the predicted %d rows", part.window, pred);
            } else if (r.score < JOIN_MIN_SCORE) {
                logf(Level::Warning, "join at window %d: weak match (correlation %.3f); using the predicted overlap",
                     part.window, r.score);
                o = pred;
                dx = 0;
            } else {
                logf(Level::Info, "join at window %d: overlap %d rows (predicted %d), sideways %+d px, correlation %.3f",
                     part.window, o, pred, dx, r.score);
            }
            o = std::max(0, std::min({o, img.h, used[j - 1].second - used[j - 1].first}));
        }
        // The new part replaces the overlap; rows of the previous part past its window's
        // nominal end that the new part doesn't cover fill the gap: match their brightness.
        int stop = prev.h - o;
        int nominal = std::max(0, ceil_div(window_height - prev_part.ymin, pitch));
        if (stop > nominal && o > 0) {
            // Light lost past the end grows with the distance d (units): f(d) = 1 - rate * d.
            // The rate per channel is estimated from the first overlap rows, where both
            // windows show the same film.
            int W = img.w, m = std::abs(dx) + std::max(4, W / 10);
            std::vector<std::vector<double>> rates(static_cast<size_t>(C));
            int nr = 0;
            for (int i = 0; i < std::min(8, o); i++) {
                int d = prev_part.ymin + (stop + i) * pitch - window_height + 1;
                if (d <= 0) continue;
                nr++;
                for (int c = 0; c < C; c++) {
                    std::vector<double> va, vb;
                    for (int x = m; x < W - m; x++) {
                        va.push_back(prev.at(stop + i, x + dx, c));
                        vb.push_back(img.at(i, x, c));
                    }
                    double am = median(va), bm = median(vb);
                    rates[size_t(c)].push_back((1.0 - am / std::max(bm, 1e-6)) / d);
                }
            }
            std::vector<double> rate(static_cast<size_t>(C), 0.0);
            if (nr)
                for (int c = 0; c < C; c++) rate[size_t(c)] = median(rates[size_t(c)]);
            gains.push_back({j - 1, nominal, rate, prev_part.ymin});
            std::string rs;
            for (int c = 0; c < C; c++) rs += strf("%s%.4f", c ? "/" : "", rate[size_t(c)]);
            logf(Level::Info, "join at window %d: %d row(s) of film skipped between windows; filled from window %d "
                 "(light loss past its end %s per unit)", part.window, stop - nominal, prev_part.window, rs.c_str());
        }
        used[j - 1].second = stop;
        offs.push_back(offs.back() + dx);
        end = part.start + img.h * pitch;
    }
    int W = pieces[0].second.w;
    int lo = std::max(0, *std::max_element(offs.begin(), offs.end()));
    int hi = W + std::min(0, *std::min_element(offs.begin(), offs.end()));
    int total = 0;
    for (auto& u : used) total += std::max(0, u.second - u.first);
    Image out(total, hi - lo, C, pieces[0].second.bits);
    int row = 0;
    double full = out.full();
    for (size_t j = 0; j < np; j++) {
        const Image& img = pieces[j].second;
        auto [a, b] = used[j];
        if (j == np - 1) {
            // rows past this window's end that no later window replaced: undo the typical light loss
            int nominal = std::max(0, ceil_div(window_height - pieces[j].first.ymin, pitch));
            if (b > nominal) gains.push_back({j, nominal, std::vector<double>(size_t(C), END_FALLOFF), pieces[j].first.ymin});
        }
        for (int y = a; y < b; y++, row++) {
            const uint16_t* src = &img.px[(size_t(y) * img.w + (lo - offs[j])) * C];
            std::copy(src, src + size_t(hi - lo) * C, &out.px[size_t(row) * out.w * C]);
        }
        for (auto& gn : gains) {
            if (gn.part != j || b <= gn.first) continue;
            int r0 = std::max(gn.first, a);
            for (int y = r0; y < b; y++) {
                int d = gn.ymin + y * pitch - window_height + 1;
                uint16_t* dst = &out.px[size_t(row - (b - y)) * out.w * C];
                for (int c = 0; c < C; c++) {
                    double g = 1.0 / std::max(1.0 - d * gn.rate[size_t(c)], 0.2);
                    for (int x = 0; x < out.w; x++) {
                        double v = std::nearbyint(dst[size_t(x) * C + c] * g);
                        dst[size_t(x) * C + c] = uint16_t(std::clamp(v, 0.0, full));
                    }
                }
            }
        }
    }
    if (info) {
        info->rows = used;
        info->dx = offs;
        info->cols = {lo, hi};
    }
    return out;
}

// ---------------------------------------------------------------- scanning

Layout survey(Coolscan& cs, const ScanSettings& base, std::optional<int> dpi, const Progress& progress) {
    const DeviceInfo& i = cs.info;
    ScanSettings s0 = base;
    s0.preview = true;
    s0.negative = false;
    s0.infrared = false;
    s0.samples_per_scan = 1;
    s0.frame = 1;
    s0.subframe_mm = 0.0;
    s0.ymin.reset();
    s0.ymax.reset();
    s0.autofocus = false;
    s0.preview_resolution = dpi ? *dpi : std::max(i.resx_max / 10, i.resx_min);
    // Meter on window 1: it includes the empty gate before the strip, the brightest thing
    // there is, so nothing clips in any window.
    s0.exposure_rgb = meter_exposure(cs, s0, MeterOptions{}, progress);
    s0.exposure = 1.0;
    std::vector<Image> images;
    int pitch = 10;
    std::optional<int> last;
    double level = 0;
    int nwin = std::max(1, i.n_frames);
    for (int k = 1; k <= nwin; k++) {
        ScanSettings s = s0;
        s.frame = k;
        Image img;
        Geometry g;
        try {
            Progress p;
            if (progress)
                p = [&](const std::string&, double f) {
                    return progress(strf("Finding the pictures: window %d", k), (k - 1 + std::max(f, 0.0)) / nwin);
                };
            img = read_scan(cs, s, &g, p);
        } catch (const NoFilmError&) {
            logf(Level::Info, "survey: no film in window %d", k);
            break;
        }
        if (looks_empty(img)) {
            logf(Level::Info, "survey: window %d is all black (no film)", k);
            break;
        }
        pitch = g.pitchy;
        Image img8 = gamma_8bit(img.channels(0, 3));
        images.push_back(img8);
        if (k == 1) level = gate_level_of(img8);
        auto tail = runs(gate_rows(img8, level));
        if (!tail.empty() && tail.back().second == img8.h && tail.back().second - tail.back().first > img8.h / 2) {
            logf(Level::Info, "survey: window %d ends in empty gate; end of the strip", k);
            last = k;
            break;
        }
    }
    if (images.empty()) throw NoFilmError("no film found in any window");
    auto [o12, score] = survey_overlap(images, pitch, i.unit_mm());
    bool known = true;
    if (images.size() >= 2 && score < OVERLAP_MIN_SCORE) {
        if (progress && !progress("Measuring the window 1/2 overlap", -1)) throw Cancelled();
        Located f = measure_overlap(cs, s0, 2, nullptr);
        if (f.score >= FINE_MIN_SCORE) {
            o12 = f.units;
            logf(Level::Info, "window 1 overlaps window 2 by %d units (%.2f mm; measured on film grain at full "
                 "resolution, sideways %+d px, correlation %.3f; the survey couldn't: %.3f)",
                 f.units, f.units * i.unit_mm(), f.dx, f.score, score);
        } else {
            o12 = 0;
            known = false;
            logf(Level::Info, "the overlap of windows 1 and 2 couldn't be measured (survey %.3f, film grain %.3f: "
                 "probably clear film there); assuming they meet end to end", score, f.score);
        }
    }
    int H = i.boundaryy;
    std::map<int, int> starts;
    std::set<int> unlocated;
    int k = LOCATE_WINDOW;
    if (int(images.size()) >= k) {
        Layout tmp;
        tmp.window_height = H;
        tmp.overlap12 = o12;
        tmp.starts = starts;
        int prev = tmp.window_start(k - 1);
        auto [o, sc] = find_overlap(images[size_t(k - 2)], images[size_t(k - 1)],
                                    int(MIN_OVERLAP_MM / (pitch * i.unit_mm())), images[size_t(k - 2)].h / 2);
        if (sc >= OVERLAP_MIN_SCORE) {
            starts[k] = prev + H - o * pitch;
            logf(Level::Info, "window %d starts %d units before window %d's end (survey, correlation %.3f)", k,
                 o * pitch, k - 1, sc);
        } else {
            if (progress && !progress(strf("Locating window %d", k), -1)) throw Cancelled();
            Located f = measure_overlap(cs, s0, k, nullptr);
            if (f.score >= FINE_MIN_SCORE) {
                starts[k] = prev + H - f.units;
                logf(Level::Info, "window %d starts %d units before window %d's end (film grain at full resolution, "
                     "sideways %+d px, correlation %.3f)", k, f.units, k - 1, f.dx, f.score);
            } else {
                unlocated.insert(k);
                logf(Level::Info, "window %d couldn't be located against window %d (survey %.3f, film grain %.3f)", k,
                     k - 1, sc, f.score);
            }
        }
    }
    Layout lay = analyse(images, H, pitch, i.unit_mm(), o12, known, starts, unlocated);
    lay.last_window = last;
    lay.gate_level = level;
    return lay;
}

Image survey_montage(const Layout& lay) {
    int h = 0, w = 0;
    for (auto& win : lay.windows) {
        h = std::max(h, win.image.h);
        w += win.image.w + 8;
    }
    Image out(h, w, 3, 8);
    std::fill(out.px.begin(), out.px.end(), 255);
    int x0 = 0;
    for (auto& win : lay.windows) {
        for (int y = 0; y < win.image.h; y++)
            for (int x = 0; x < win.image.w; x++)
                for (int c = 0; c < 3; c++) out.at(y, x0 + x, c) = win.image.at(y, x, c);
        x0 += win.image.w + 8;
    }
    return out;
}

}  // namespace cs
