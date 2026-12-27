// SPDX-License-Identifier: GPL-2.0-only
#include "filters.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>

namespace cs {

size_t Mask::count() const { return size_t(std::count(v.begin(), v.end(), uint8_t(1))); }
bool Mask::any() const { return std::find(v.begin(), v.end(), uint8_t(1)) != v.end(); }

FImage to_float(const Image& img) {
    FImage f(img.h, img.w, img.c);
    for (size_t i = 0; i < img.px.size(); i++) f.px[i] = float(img.px[i]);
    return f;
}

Plane channel(const Image& img, int c) {
    Plane p(img.h, img.w);
    for (size_t i = 0; i < p.size(); i++) p.v[i] = float(img.px[i * img.c + c]);
    return p;
}

Plane channel(const FImage& img, int c) {
    Plane p(img.h, img.w);
    for (size_t i = 0; i < p.size(); i++) p.v[i] = img.px[i * img.c + c];
    return p;
}

Mask operator&(const Mask& a, const Mask& b) {
    Mask m(a.h, a.w);
    for (size_t i = 0; i < m.size(); i++) m.v[i] = a.v[i] & b.v[i];
    return m;
}
Mask operator|(const Mask& a, const Mask& b) {
    Mask m(a.h, a.w);
    for (size_t i = 0; i < m.size(); i++) m.v[i] = a.v[i] | b.v[i];
    return m;
}
Mask operator~(const Mask& a) {
    Mask m(a.h, a.w);
    for (size_t i = 0; i < m.size(); i++) m.v[i] = !a.v[i];
    return m;
}

// ---------------------------------------------------------------- max / min

namespace {

// Max (or min) over [i-r, i+r] clipped to [0, n): a monotonic deque, O(1) per sample.
template <class T, class Cmp>
void sliding_extreme(const T* in, T* out, int n, int r, std::vector<int>& dq, Cmp better) {
    if (r <= 0) {
        std::copy(in, in + n, out);
        return;
    }
    dq.resize(size_t(n));
    int head = 0, tail = 0;
    int next = 0;  // next index to push
    for (int i = 0; i < n; i++) {
        int hi = std::min(n - 1, i + r), lo = i - r;
        while (next <= hi) {
            while (tail > head && !better(in[dq[size_t(tail - 1)]], in[next])) tail--;
            dq[size_t(tail++)] = next++;
        }
        while (dq[size_t(head)] < lo) head++;
        out[i] = in[dq[size_t(head)]];
    }
}

// Separable: rows first, then columns.
template <class T, class Cmp>
void filter2d(const T* in, T* out, int h, int w, int r, Cmp better) {
    std::vector<T> tmp(static_cast<size_t>(h) * w), col(static_cast<size_t>(h)), colout(static_cast<size_t>(h));
    std::vector<int> dq;
    for (int y = 0; y < h; y++) sliding_extreme(in + size_t(y) * w, tmp.data() + size_t(y) * w, w, r, dq, better);
    for (int x = 0; x < w; x++) {
        for (int y = 0; y < h; y++) col[size_t(y)] = tmp[size_t(y) * w + x];
        sliding_extreme(col.data(), colout.data(), h, r, dq, better);
        for (int y = 0; y < h; y++) out[size_t(y) * w + x] = colout[size_t(y)];
    }
}

}  // namespace

Plane max_filter(const Plane& a, int r) {
    Plane o(a.h, a.w);
    filter2d(a.v.data(), o.v.data(), a.h, a.w, r, [](float x, float y) { return x > y; });
    return o;
}

Plane min_filter(const Plane& a, int r) {
    Plane o(a.h, a.w);
    filter2d(a.v.data(), o.v.data(), a.h, a.w, r, [](float x, float y) { return x < y; });
    return o;
}

Mask dilate(const Mask& m, int r) {
    if (r <= 0) return m;
    Mask o(m.h, m.w);
    filter2d(m.v.data(), o.v.data(), m.h, m.w, r, [](uint8_t x, uint8_t y) { return x > y; });
    return o;
}

Mask erode(const Mask& m, int r) { return ~dilate(~m, r); }

// ---------------------------------------------------------------- box filters

namespace {
// Index i mirrored into [0, n) without repeating the edge sample (numpy's "reflect").
inline int reflect(int i, int n) {
    if (n == 1) return 0;
    int period = 2 * (n - 1);
    i %= period;
    if (i < 0) i += period;
    return i >= n ? period - i : i;
}
}  // namespace

Plane box_mean(const Plane& a, int r) {
    if (r <= 0) return a;
    int h = a.h, w = a.w, k = 2 * r + 1;
    double norm = 1.0 / (double(k) * k);
    // horizontal window sums (double), then vertical running sums
    std::vector<double> hs(size_t(h) * w);
    std::vector<double> pre(size_t(w + 2 * r + 1));
    for (int y = 0; y < h; y++) {
        const float* row = &a.v[size_t(y) * w];
        pre[0] = 0;
        for (int i = 0; i < w + 2 * r; i++) pre[size_t(i + 1)] = pre[size_t(i)] + row[reflect(i - r, w)];
        double* out = &hs[size_t(y) * w];
        for (int x = 0; x < w; x++) out[x] = pre[size_t(x + k)] - pre[size_t(x)];
    }
    Plane o(h, w);
    std::vector<double> acc(size_t(w), 0.0);
    for (int i = -r; i <= r; i++) {
        const double* row = &hs[size_t(reflect(i, h)) * w];
        for (int x = 0; x < w; x++) acc[size_t(x)] += row[x];
    }
    for (int y = 0; y < h; y++) {
        float* out = &o.v[size_t(y) * w];
        for (int x = 0; x < w; x++) out[x] = float(acc[size_t(x)] * norm);
        if (y + 1 < h) {
            const double* add = &hs[size_t(reflect(y + 1 + r, h)) * w];
            const double* sub = &hs[size_t(reflect(y - r, h)) * w];
            for (int x = 0; x < w; x++) acc[size_t(x)] += add[x] - sub[x];
        }
    }
    return o;
}

Plane box_sum(const Plane& a, int r) {
    Plane m = box_mean(a, r);
    float k = float((2 * r + 1) * (2 * r + 1));
    for (float& x : m.v) x *= k;
    return m;
}

// ---------------------------------------------------------------- reconstruction

// Each step grows only from the pixels added in the previous one, which gives the same
// result as Python's repeated dilate(cur, 1) & allowed without rescanning the whole mask.
Mask reconstruct(const Mask& seeds, const Mask& allowed, int max_iter) {
    int h = seeds.h, w = seeds.w;
    Mask cur = seeds & allowed;
    std::vector<int32_t> frontier, next;
    for (size_t i = 0; i < cur.size(); i++)
        if (cur.v[i]) frontier.push_back(int32_t(i));
    for (int it = 0; it < max_iter && !frontier.empty(); it++) {
        next.clear();
        for (int32_t i : frontier) {
            int y = i / w, x = i % w;
            for (int dy = -1; dy <= 1; dy++) {
                int yy = y + dy;
                if (yy < 0 || yy >= h) continue;
                for (int dx = -1; dx <= 1; dx++) {
                    int xx = x + dx;
                    if (xx < 0 || xx >= w) continue;
                    size_t j = size_t(yy) * w + xx;
                    if (!cur.v[j] && allowed.v[j]) {
                        cur.v[j] = 1;
                        next.push_back(int32_t(j));
                    }
                }
            }
        }
        frontier.swap(next);
    }
    return cur;
}

// ---------------------------------------------------------------- statistics

float median(std::vector<float>& v) {
    if (v.empty()) return std::numeric_limits<float>::quiet_NaN();
    size_t m = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + long(m), v.end());
    float hi = v[m];
    if (v.size() % 2) return hi;
    float lo = *std::max_element(v.begin(), v.begin() + long(m));
    return float((double(lo) + double(hi)) / 2.0);
}

double median(std::vector<double>& v) {
    if (v.empty()) return std::numeric_limits<double>::quiet_NaN();
    size_t m = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + long(m), v.end());
    double hi = v[m];
    if (v.size() % 2) return hi;
    double lo = *std::max_element(v.begin(), v.begin() + long(m));
    return (lo + hi) / 2.0;
}

float mad(std::vector<float>& v) {
    float m = median(v);
    for (float& x : v) x = std::fabs(x - m);
    return float(double(median(v)) / 0.674);
}

namespace {

// Pillow's bilinear resize ("F" images): separable, horizontal pass first; weights from
// a triangle filter of support 1 (upscaling), normalised; sums in double.
struct Coeffs {
    std::vector<int> xmin, xn;
    std::vector<double> k;  // ksize per output
    int ksize = 0;
};

Coeffs pil_coeffs(int in_size, int out_size) {
    double scale = double(in_size) / out_size, filterscale = std::max(scale, 1.0);
    double support = 1.0 * filterscale;
    Coeffs c;
    c.ksize = int(std::ceil(support)) * 2 + 1;
    c.xmin.resize(size_t(out_size));
    c.xn.resize(size_t(out_size));
    c.k.assign(size_t(out_size) * c.ksize, 0.0);
    for (int xx = 0; xx < out_size; xx++) {
        double center = (xx + 0.5) * scale, ww = 0.0, ss = 1.0 / filterscale;
        int xmin = int(center - support + 0.5);
        if (xmin < 0) xmin = 0;
        int xmax = int(center + support + 0.5);
        if (xmax > in_size) xmax = in_size;
        xmax -= xmin;
        double* k = &c.k[size_t(xx) * c.ksize];
        for (int x = 0; x < xmax; x++) {
            double t = std::fabs((x + xmin - center + 0.5) * ss);
            double wgt = t < 1.0 ? 1.0 - t : 0.0;
            k[x] = wgt;
            ww += wgt;
        }
        for (int x = 0; x < xmax; x++)
            if (ww != 0.0) k[x] /= ww;
        c.xmin[size_t(xx)] = xmin;
        c.xn[size_t(xx)] = xmax;
    }
    return c;
}

Plane pil_resize_bilinear(const Plane& in, int out_h, int out_w) {
    Plane tmp(in.h, out_w);
    if (out_w != in.w) {
        Coeffs c = pil_coeffs(in.w, out_w);
        for (int y = 0; y < in.h; y++)
            for (int x = 0; x < out_w; x++) {
                double ss = 0.0;
                const double* k = &c.k[size_t(x) * c.ksize];
                for (int i = 0; i < c.xn[size_t(x)]; i++) ss += in.at(y, c.xmin[size_t(x)] + i) * k[i];
                tmp.at(y, x) = float(ss);
            }
    } else {
        tmp = in;
    }
    if (out_h == in.h) return tmp;
    Plane out(out_h, out_w);
    Coeffs c = pil_coeffs(in.h, out_h);
    for (int y = 0; y < out_h; y++) {
        const double* k = &c.k[size_t(y) * c.ksize];
        for (int x = 0; x < out_w; x++) {
            double ss = 0.0;
            for (int i = 0; i < c.xn[size_t(y)]; i++) ss += tmp.at(c.xmin[size_t(y)] + i, x) * k[i];
            out.at(y, x) = float(ss);
        }
    }
    return out;
}

}  // namespace

Plane block_stat_map(const Plane& a, const Mask& valid, int block, const std::function<float(std::vector<float>&)>& fn,
                     float def) {
    int H = a.h, W = a.w;
    int nby = (H + block - 1) / block, nbx = (W + block - 1) / block;
    Plane grid(nby, nbx, std::numeric_limits<float>::quiet_NaN());
    std::vector<float> vals;
    std::vector<float> good;
    for (int by = 0; by < nby; by++)
        for (int bx = 0; bx < nbx; bx++) {
            vals.clear();
            for (int y = by * block; y < std::min(H, (by + 1) * block); y++)
                for (int x = bx * block; x < std::min(W, (bx + 1) * block); x++)
                    if (valid.at(y, x)) vals.push_back(a.at(y, x));
            if (int(vals.size()) >= block * block / 8) {  // enough valid pixels to trust
                grid.at(by, bx) = fn(vals);
                good.push_back(grid.at(by, bx));
            }
        }
    if (good.empty()) {
        std::fill(grid.v.begin(), grid.v.end(), def);
    } else {
        float m = median(good);
        for (float& g : grid.v)
            if (std::isnan(g)) g = m;
    }
    return pil_resize_bilinear(grid, H, W);
}

// ---------------------------------------------------------------- components

// Two passes with union-find: provisional labels from the neighbours already seen (left
// and the three above), merged where they meet, then renumbered.
std::vector<int32_t> label(const Mask& m, int& n) {
    int h = m.h, w = m.w;
    std::vector<int32_t> lab(m.size(), 0);
    std::vector<int32_t> parent{0};
    auto find = [&](int32_t i) {
        while (parent[size_t(i)] != i) {
            parent[size_t(i)] = parent[size_t(parent[size_t(i)])];
            i = parent[size_t(i)];
        }
        return i;
    };
    auto unite = [&](int32_t a, int32_t b) {
        a = find(a);
        b = find(b);
        if (a != b) parent[size_t(std::max(a, b))] = std::min(a, b);
    };
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t i = size_t(y) * w + x;
            if (!m.v[i]) continue;
            int32_t best = 0;
            const int nb[4][2] = {{0, -1}, {-1, -1}, {-1, 0}, {-1, 1}};
            for (auto& d : nb) {
                int yy = y + d[0], xx = x + d[1];
                if (yy < 0 || xx < 0 || xx >= w) continue;
                int32_t l = lab[size_t(yy) * w + xx];
                if (!l) continue;
                if (!best) best = l;
                else unite(best, l);
            }
            if (!best) {
                best = int32_t(parent.size());
                parent.push_back(best);
            }
            lab[i] = best;
        }
    // final labels, numbered in raster order of each component's first pixel
    std::vector<int32_t> map(parent.size(), 0);
    n = 0;
    for (size_t i = 0; i < lab.size(); i++) {
        if (!lab[i]) continue;
        int32_t r = find(lab[i]);
        if (!map[size_t(r)]) map[size_t(r)] = ++n;
        lab[i] = map[size_t(r)];
    }
    return lab;
}

Components components(const std::vector<int32_t>& lab, int n, int h, int w, const Plane& value) {
    Components c;
    std::vector<int> y0(size_t(n) + 1, 1 << 30), y1(size_t(n) + 1, 0), x0(size_t(n) + 1, 1 << 30), x1(size_t(n) + 1, 0);
    std::vector<double> sum(size_t(n) + 1, 0.0);
    c.area.assign(size_t(n) + 1, 0.0);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int32_t l = lab[size_t(y) * w + x];
            if (!l) continue;
            size_t k = size_t(l);
            c.area[k] += 1;
            y0[k] = std::min(y0[k], y);
            y1[k] = std::max(y1[k], y);
            x0[k] = std::min(x0[k], x);
            x1[k] = std::max(x1[k], x);
            sum[k] += value.at(y, x);
        }
    c.size.assign(size_t(n) + 1, 0.0);
    c.mean.assign(size_t(n) + 1, 0.0);
    for (size_t k = 1; k <= size_t(n); k++) {
        c.size[k] = std::hypot(double(y1[k] - y0[k] + 1), double(x1[k] - x0[k] + 1));
        c.mean[k] = sum[k] / std::max(c.area[k], 1.0);
    }
    // label 0 (background) as Python computes it: hypot of an empty box
    c.size[0] = std::hypot(double(0 - (1 << 30) + 1), double(0 - (1 << 30) + 1));
    return c;
}

// ---------------------------------------------------------------- inpainting

Image inpaint(const Image& img, const Mask& mask, const Mask* valid, int smooth_iter) {
    int h = img.h, w = img.w;
    Image out = img;
    if (!mask.any()) return out;
    Mask known = ~mask;
    if (valid) known = known & *valid;
    Plane kf(h, w);
    for (size_t i = 0; i < kf.size(); i++) kf.v[i] = known.v[i];
    // Normalised convolution at radii 2, 4, ... 256: each masked pixel takes the mean of the
    // known pixels in the smallest square that has any. The radii at which each masked
    // pixel gets filled don't depend on the channel.
    std::vector<Plane> dens;
    std::vector<Mask> fill_at;
    {
        Mask todo = mask;
        for (int r = 2; todo.any() && r <= 256; r *= 2) {
            Plane den = box_sum(kf, r);
            Mask ok(h, w);
            for (size_t i = 0; i < ok.size(); i++) {
                ok.v[i] = todo.v[i] && den.v[i] > 0.5f;  // at least one known pixel in reach
                if (ok.v[i]) todo.v[i] = 0;
            }
            dens.push_back(std::move(den));
            fill_at.push_back(std::move(ok));
        }
    }
    // bounding box of the mask (+2) for the smoothing
    int y0 = h, y1 = -1, x0 = w, x1 = -1;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            if (mask.at(y, x)) {
                y0 = std::min(y0, y);
                y1 = std::max(y1, y);
                x0 = std::min(x0, x);
                x1 = std::max(x1, x);
            }
    y0 = std::max(0, y0 - 2);
    y1 = std::min(h, y1 + 3);
    x0 = std::max(0, x0 - 2);
    x1 = std::min(w, x1 + 3);
    int sh = y1 - y0, sw = x1 - x0;
    std::vector<int32_t> todo_px;  // masked pixels, in sub-box coordinates
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            if (mask.at(y, x)) todo_px.push_back(int32_t((y - y0) * sw + (x - x0)));
    double top = img.full();
    for (int c = 0; c < img.c; c++) {
        Plane o = channel(img, c);
        Plane ok_vals(h, w);
        for (size_t i = 0; i < o.size(); i++) ok_vals.v[i] = o.v[i] * kf.v[i];
        for (size_t k = 0; k < dens.size(); k++) {
            int r = 2 << k;
            Plane num = box_sum(ok_vals, r);
            const Plane& den = dens[k];
            for (size_t i = 0; i < o.size(); i++)
                if (fill_at[k].v[i]) o.v[i] = num.v[i] / den.v[i];
        }
        if (smooth_iter > 0) {
            // Jacobi relaxation on the sub-box, neighbours wrapping around it (np.roll)
            std::vector<float> sub(size_t(sh) * sw), nv(todo_px.size());
            for (int y = 0; y < sh; y++)
                for (int x = 0; x < sw; x++) sub[size_t(y) * sw + x] = o.at(y0 + y, x0 + x);
            for (int it = 0; it < smooth_iter; it++) {
                for (size_t k = 0; k < todo_px.size(); k++) {
                    int y = todo_px[k] / sw, x = todo_px[k] % sw;
                    int yu = (y - 1 + sh) % sh, yd = (y + 1) % sh, xl = (x - 1 + sw) % sw, xr = (x + 1) % sw;
                    nv[k] = (sub[size_t(yu) * sw + x] + sub[size_t(yd) * sw + x] + sub[size_t(y) * sw + xl] +
                             sub[size_t(y) * sw + xr]) * 0.25f;
                }
                for (size_t k = 0; k < todo_px.size(); k++) sub[size_t(todo_px[k])] = nv[k];
            }
            for (size_t k = 0; k < todo_px.size(); k++) {
                int y = todo_px[k] / sw, x = todo_px[k] % sw;
                o.at(y0 + y, x0 + x) = sub[size_t(todo_px[k])];
            }
        }
        for (size_t i = 0; i < o.size(); i++)
            if (mask.v[i]) out.px[i * img.c + c] = uint16_t(std::clamp(std::nearbyint(double(o.v[i])), 0.0, top));
    }
    return out;
}

}  // namespace cs
