// SPDX-License-Identifier: GPL-2.0-only
#include "session.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace cs {

std::unique_ptr<Coolscan> connect_scanner(const OpenOptions& o) {
    std::unique_ptr<Transport> t;
    double poll = 1.0;
    if (o.simulate) {
        t = std::make_unique<SimulatedScanner>(o.sim);
        poll = 0.01;  // the simulator is busy for a number of polls, not for a time
    } else {
        t = open_usb(30000, o.trace, o.quiet);
    }
    auto cs = std::make_unique<Coolscan>(std::move(t), 120, poll);
    if (o.read_kb) cs->read_chunk_bytes = *o.read_kb * 1024;
    return cs;
}

std::unique_ptr<Coolscan> open_scanner(const OpenOptions& o) {
    auto cs = connect_scanner(o);
    cs->open();
    if (o.frame_offset) {
        logf(Level::Info, "frame offset %d (instead of %d)", *o.frame_offset, cs->info.frame_offset);
        cs->info.frame_offset = *o.frame_offset;
    }
    return cs;
}

namespace {

// An 8-bit preview of the frame at exposure `rgb` and the scanner's lowest resolution, for
// metering.
Image quick_scan(Coolscan& cs, const ScanSettings& base, const std::array<double, 3>& rgb) {
    ScanSettings s = base;
    s.preview = true;
    s.negative = false;
    s.infrared = false;
    s.samples_per_scan = 1;
    s.ae = s.aewb = s.autofocus = false;
    s.exposure = 1.0;
    s.exposure_rgb = rgb;
    s.preview_resolution = cs.info.resx_min ? std::optional<int>(cs.info.resx_min) : std::nullopt;
    Geometry g = cs.start(s);
    Image img(g.height, g.width, g.n_colors, 8);
    int per = cs.lines_per_read(g, s);
    size_t n = g.line_bytes_in();
    while (cs.lines_read() < g.height) {
        int y0 = cs.lines_read();
        Bytes chunk = cs.read_lines(g, s, per);
        for (size_t i = 0, y = size_t(y0); i < chunk.size(); i += n, y++) decode_line(&chunk[i], n, g, 1, img, int(y));
    }
    cs.finish();
    return img;
}

}  // namespace

std::array<double, 3> meter_exposure(Coolscan& cs, const ScanSettings& base, const MeterOptions& m,
                                     const Progress& progress) {
    std::array<double, 3> ref = base.exposure_rgb;
    double factor = m.start_factor;
    auto scaled = [&](double f) { return std::array<double, 3>{ref[0] * f, ref[1] * f, ref[2] * f}; };
    for (int attempt = 0; attempt < m.tries; attempt++) {
        if (progress && !progress("Metering", -1)) throw Cancelled();
        auto rgb = scaled(factor);
        Image img = quick_scan(cs, base, rgb);
        size_t n = size_t(img.h) * img.w;
        std::array<std::vector<double>, 3> ch;
        for (size_t i = 0; i < n; i++) {
            const uint16_t* p = &img.px[i * img.c];
            // Nearly black pixels (below 3% of full scale) don't count.
            if (std::max({p[0], p[1], p[2]}) > 255 * 0.03)
                for (int c = 0; c < 3; c++) ch[size_t(c)].push_back(p[c]);
        }
        if (ch[0].size() < 100) {
            logf(Level::Warning, "metering: frame looks empty/black; keeping exposure factor %.2f", factor);
            return rgb;
        }
        double pc[3];
        for (int c = 0; c < 3; c++) pc[c] = percentile(ch[size_t(c)], m.pct);
        double p = std::max({pc[0], pc[1], pc[2]});
        logf(Level::Info, "metering pass %d: exposure x%.3f -> highlights at %.0f/255 (R %.0f, G %.0f, B %.0f)",
             attempt + 1, factor, p, pc[0], pc[1], pc[2]);
        if (p >= 250) {  // still clipped: can't measure, back off and retry
            factor *= 0.35;
            continue;
        }
        if (m.balance) {
            double f[3];
            for (int c = 0; c < 3; c++) {
                f[c] = factor * (m.target * 255.0) / std::max(pc[c], 1.0);
                if (f[c] > m.max_factor) {
                    logf(Level::Warning, "metering: %c channel very dense, capping at x%.1f of default", "RGB"[c], m.max_factor);
                    f[c] = m.max_factor;
                }
            }
            std::array<double, 3> out{ref[0] * f[0], ref[1] * f[1], ref[2] * f[2]};
            logf(Level::Info, "metered exposure (balanced): x%.3f, x%.3f, x%.3f of default (R,G,B = %.0f, %.0f, %.0f)",
                 f[0], f[1], f[2], out[0], out[1], out[2]);
            return out;
        }
        double nf = factor * (m.target * 255.0) / std::max(p, 1.0);
        if (nf > m.max_factor) {
            logf(Level::Warning, "metering: dense frame, capping exposure at x%.1f of default", m.max_factor);
            nf = m.max_factor;
        }
        auto out = scaled(nf);
        logf(Level::Info, "metered exposure: x%.3f of default (R,G,B = %.0f, %.0f, %.0f)", nf, out[0], out[1], out[2]);
        return out;
    }
    logf(Level::Warning, "metering: highlights still clipped at x%.3f; using that", factor);
    return scaled(factor);
}

Image read_scan(Coolscan& cs, ScanSettings& s, Geometry* g_out, const Progress& progress) {
    Geometry g = cs.start(s);
    logf(Level::Info, "Scanning %d x %d px at %d dpi, %d-bit, %d channel(s)%s", g.width, g.height, g.real_resx,
         g.real_depth, g.n_colors, s.negative ? ", negative" : "");
    std::string ex;
    for (int k = 0; k < g.n_colors; k++)
        ex += strf("%s%c=%u", k ? ", " : "", "RGBI"[k], g.exposure.count(COLOR_CODES[size_t(k)]) ? g.exposure[COLOR_CODES[size_t(k)]] : 0);
    logf(Level::Info, "Exposure (10 ns units): %s", ex.c_str());
    Image img(g.height, g.width, g.n_colors, g.bytes_per_pixel == 2 ? 16 : 8);
    double t0 = now_s();
    int per = cs.lines_per_read(g, s);
    size_t n = g.line_bytes_in() * size_t(s.samples_per_scan);
    while (cs.lines_read() < g.height) {
        if (progress && !progress("Scanning", double(cs.lines_read()) / g.height)) {
            logf(Level::Info, "Cancelled, stopping the scanner...");
            cs.cancel();
            throw Cancelled();
        }
        int y0 = cs.lines_read();
        Bytes chunk = cs.read_lines(g, s, per);
        for (size_t i = 0, y = size_t(y0); i < chunk.size(); i += n, y++)
            decode_line(&chunk[i], n, g, s.samples_per_scan, img, int(y));
    }
    cs.finish();
    if (progress) progress("Scanning", 1.0);
    logf(Level::Info, "Scan finished in %.1f s (%d line(s) per READ)", now_s() - t0, per);
    if (g_out) *g_out = g;
    return img;
}

void log_clipping(const Image& img) {
    auto clip = clipped_fraction(img);
    double mx = std::max({clip[0], clip[1], clip[2]});
    logf(mx > 0.005 ? Level::Warning : Level::Info, "Clipped highlights: R %.2f%%, G %.2f%%, B %.2f%%%s",
         100 * clip[0], 100 * clip[1], 100 * clip[2], mx > 0.005 ? " - consider a lower exposure" : "");
}

void check_exposure_ev(double ev) {
    if (!(ev >= -3.0 && ev <= 3.0))
        throw std::invalid_argument(strf("exposure adjustment must be between -3 and +3 stops, not %g", ev));
}

std::array<double, 3> adjust_exposure(const std::array<double, 3>& rgb, double ev) {
    if (ev == 0.0) return rgb;
    double f = std::pow(2.0, ev);
    std::array<double, 3> out{rgb[0] * f, rgb[1] * f, rgb[2] * f};
    logf(Level::Info, "exposure adjusted by %+.2g EV (x%.3f): R,G,B = %.0f, %.0f, %.0f", ev, f, out[0], out[1], out[2]);
    return out;
}

Image run_scan(Coolscan& cs, ScanSettings& s, const RunOptions& r, Geometry* g_out, const Progress& progress) {
    check_exposure_ev(r.exposure_ev);
    if (!s.preview) s.depth = r.depth == 8 ? 8 : cs.info.maxbits;
    if (r.meter && !s.ae && !s.aewb) {
        MeterOptions m;
        m.balance = r.meter_balance.value_or(r.color);
        s.exposure_rgb = meter_exposure(cs, s, m, progress);
        s.exposure = 1.0;
    }
    if (r.exposure_ev != 0.0) {
        if (s.ae || s.aewb)
            logf(Level::Warning, "the exposure adjustment isn't used with the scanner's auto-exposure (--ae / --aewb)");
        else
            s.exposure_rgb = adjust_exposure(s.exposure_rgb, r.exposure_ev);
    }
    Geometry g;
    Image img = read_scan(cs, s, &g, progress);
    if (cs.info.n_frames > 1 && looks_empty(img))
        logf(Level::Warning, "Frame %d is all black: probably no film there (past the end of the strip?). "
             "The scanner reported %d frame(s).", s.frame, cs.info.n_frames);
    log_clipping(img);
    if (g_out) *g_out = g;
    return img;
}

}  // namespace cs
