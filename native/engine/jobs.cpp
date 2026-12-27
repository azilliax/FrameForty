// SPDX-License-Identifier: GPL-2.0-only
#include "jobs.hpp"

#include <cmath>
#include <stdexcept>

#include "awake.hpp"
#include "fileio.hpp"
#include "process.hpp"
#include "strip.hpp"

namespace cs {

std::string path_stem(const std::string& path) {
#ifdef _WIN32
    size_t dot = path.find_last_of('.'), slash = path.find_last_of("/\\");
#else
    size_t dot = path.find_last_of('.'), slash = path.find_last_of('/');
#endif
    return dot == std::string::npos || (slash != std::string::npos && dot < slash) ? path : path.substr(0, dot);
}

void check_rotation(int r) {
    if (r != 0 && r != 90 && r != 180 && r != 270) throw std::invalid_argument("rotation must be 0, 90, 180 or 270");
}

namespace {

// The scanner settings for a job. Only previews are inverted by the scanner; scans of
// negatives stay uninverted and are converted in software.
ScanSettings settings_for(const ScanJob& j) {
    ScanSettings s;
    s.preview = j.preview;
    s.negative = j.negative.value_or(false) && j.preview;
    s.infrared = (j.infrared || j.dust) && !j.preview;
    s.samples_per_scan = j.samples;
    s.frame = j.frame ? j.frame : 1;
    s.subframe_mm = j.frame_shift_mm;
    s.autofocus = j.autofocus.value_or(!j.preview);
    s.focus = j.focus;
    s.ae = j.ae;
    s.aewb = j.aewb;
    if (j.dpi) {
        if (j.preview) s.preview_resolution = j.dpi; else s.resolution = j.dpi;
    }
    if (j.exposure) s.exposure_rgb = *j.exposure;
    return s;
}

// Metering and depth for run_scan(); a given exposure is used as it is, not metered.
RunOptions run_options_for(const ScanJob& j) {
    RunOptions r;
    r.meter = j.meter && !j.exposure;
    r.meter_balance = j.meter_balance;
    r.color = j.color;
    r.depth = j.depth;
    r.exposure_ev = j.exposure_ev;
    return r;
}

// The exposure per channel as written into the TIFF description, "{1: 1200, 2: ...}"
// (the shape of the Python dict the Python tools write).
std::string exposure_repr(const Geometry& g) {
    std::string s = "{";
    bool first = true;
    for (auto& [k, v] : g.exposure) {
        s += strf("%s%d: %u", first ? "" : ", ", k, v);
        first = false;
    }
    return s + "}";
}

}  // namespace

namespace {
JobResult strip_job(Coolscan& cs, const ScanJob& j, const Progress& progress);
}

JobResult run_preview(const OpenOptions& o, const ScanJob& j, const Progress& progress) {
    check_rotation(j.rotate);
    if (j.out.empty()) throw std::invalid_argument("preview needs an output file (.png)");
    std::unique_ptr<KeepAwake> awake;
    if (!o.simulate) awake = std::make_unique<KeepAwake>("preview");
    Image img;
    {
        auto cs = open_scanner(o);
        if (j.strip_preview && cs->info.is_strip_adapter() && !j.frame && j.frame_shift_mm == 0.0) {
            // one window would show part of a picture: show the whole strip with its pictures found
            ScanJob sj = j;
            sj.preview = false;
            sj.survey_only = true;
            sj.out = path_stem(j.out) + ".tif";
            return strip_job(*cs, sj, progress);
        }
        ScanSettings s = settings_for(j);
        img = cs::run_scan(*cs, s, run_options_for(j), nullptr, progress);
    }
    Image rgb = rotate_cw(img.channels(0, 3), j.rotate);
    write_png(j.out, j.stretch ? auto_levels_8bit(rgb) : gamma_8bit(rgb));
    logf(Level::Info, "Saved preview: %s (%d x %d)", j.out.c_str(), rgb.w, rgb.h);
    JobResult r;
    r.files = {j.out};
    r.show = j.out;
    r.width = rgb.w;
    r.height = rgb.h;
    return r;
}

namespace {

// Write a scan: the raw linear NAME.tif (+ NAME_ir.tif, proof) and, with dust removal,
// colour correction or a negative, NAME_final.tif (port of save_scan in cli.py). Without
// keep_raw (the app's default), a processed scan is saved only finished, as NAME.tif.
void save_scan(const Image& img, const Geometry& g, const DeviceInfo& info, const ScanJob& j, const std::string& out,
               JobResult& r, const Progress& progress) {
    Image rgb = rotate_cw(img.channels(0, 3), j.rotate);
    Image ir_img;
    if (img.c == 4) ir_img = rotate_cw(img.channels(3, 1), j.rotate);
    Film film = resolve_film(j.negative, rgb);
    r.film = film_name(film);
    const char* film_desc = film == Film::Colour ? NEGATIVE_DESC : film == Film::BW ? BW_DESC : "positive";
    std::string desc = strf("%s %s fw %s; %d dpi; %d-bit; %s; exposure %s", info.vendor.c_str(),
                            info.product.c_str(), info.revision.c_str(), g.real_resx, g.real_depth, film_desc,
                            exposure_repr(g).c_str());
    r.width = rgb.w;
    r.height = rgb.h;
    bool processed = j.dust || j.color || film != Film::Positive;
    bool raw = j.keep_raw || !processed;  // unprocessed, the raw scan is the finished picture
    if (raw) {
        write_tiff(out, rgb, {desc, g.real_resx, {}});
        logf(Level::Info, "Saved scan: %s (%d x %d, %s)", out.c_str(), rgb.w, rgb.h,
             rgb.bits == 16 ? "uint16" : "uint8");
        r.files.push_back(out);
        r.show = out;
        if (img.c == 4) {
            std::string ir_path = path_stem(out) + "_ir.tif";
            write_tiff(ir_path, ir_img, {desc + "; infrared", g.real_resx, {}});
            logf(Level::Info, "Saved infrared: %s", ir_path.c_str());
            r.files.push_back(ir_path);
        }
        if (j.proof) {
            std::string proof = path_stem(out) + "_proof.png";
            write_png(proof, gamma_8bit(rgb));
            logf(Level::Info, "Saved quick-look proof: %s", proof.c_str());
            r.files.push_back(proof);
            r.show = proof;
        }
    }
    if (processed) {
        ProcessOptions o;
        o.dust = j.dust;
        o.color = j.color || film != Film::Positive;
        o.film = film;
        o.sensitivity = j.sensitivity;
        o.strength = j.strength;
        o.saturation = j.saturation;
        o.save_mask = j.save_mask;
        o.proof = j.proof;
        std::string show, final_path = raw ? path_stem(out) + "_final.tif" : out;
        auto files = process_and_save(rgb, img.c == 4 ? &ir_img : nullptr, final_path, g.real_resx, desc, o, &show,
                                      progress);
        r.files.insert(r.files.end(), files.begin(), files.end());
        r.show = show.empty() ? final_path : show;
    }
}

std::string extension_of(const std::string& path) {
    std::string stem = path_stem(path);
    return path.size() > stem.size() ? path.substr(stem.size()) : std::string(".tif");
}

// The strip itself (port of cmd_strip in cli.py), on an open scanner.
JobResult strip_job(Coolscan& cs, const ScanJob& j, const Progress& progress) {
    const DeviceInfo& i = cs.info;
    if (!i.adapter.empty() && !i.is_strip_adapter())
        throw std::runtime_error("strip mode needs the SA-21 strip film adapter, but the scanner reports: " +
                                 i.adapter_desc() + ". Scan a single picture instead.");
    if (j.ae || j.aewb)
        throw std::invalid_argument("the scanner's auto-exposure isn't available for strips; drop it or name a window");
    check_exposure_ev(j.exposure_ev);
    std::string base = path_stem(j.out), ext = extension_of(j.out);
    ScanSettings s = settings_for(j);
    s.depth = j.depth == 8 ? 8 : i.maxbits;
    // (s.negative is never set: real LS-40 + SA-21 2026-12-10, the scanner inverted window 1
    // but not windows 2-5. Negatives are converted in software instead.)
    s.negative = false;
    double t0 = now_s();
    Layout lay = survey(cs, s, j.survey_dpi, progress);
    double u = i.unit_mm();
    std::string o12 = lay.overlap12_known ? strf("%.1f mm", lay.overlap12 * u) : "an unknown amount (assumed 0)";
    logf(Level::Info, "Survey: %zu window(s) with film, %zu picture(s) (%.0f s); window 1 overlaps window 2 by %s",
         lay.windows.size(), lay.pictures.size(), now_s() - t0, o12.c_str());
    for (auto& pic : lay.pictures) {
        std::string spans;
        for (auto& p : plan(lay, pic, 0, 0)) spans += strf("%swindow %d", spans.empty() ? "" : ", ", p.window);
        logf(Level::Info, "  picture %d: %6.1f-%6.1f mm along the strip, %.1f mm long, in %s", pic.number,
             pic.start * u, pic.end * u, pic.length_mm(u), spans.c_str());
    }
    JobResult r;
    if (j.survey_only || j.keep_raw) {  // finished pictures only: no survey file
        std::string survey_png = base + "_survey.png";
        write_png(survey_png, survey_montage(lay));
        logf(Level::Info, "Saved survey: %s", survey_png.c_str());
        r.files.push_back(survey_png);
        r.show = survey_png;
    }
    if (j.survey_only) return r;
    int margin = int(std::nearbyint(j.margin_mm / u));
    int reg = int(std::nearbyint(1.0 / u));  // 1 mm of overlap to register window 1 / window 2
    int pitch = cs.geometry(s).pitchy;
    std::vector<Picture> todo;
    for (auto& pic : lay.pictures)
        if (j.pictures.empty() || j.pictures.count(pic.number)) todo.push_back(pic);
    for (size_t n = 0; n < todo.size(); n++) {
        const Picture& pic = todo[n];
        auto parts = plan(lay, pic, margin, reg, pitch);
        if (parts.back().open_end)
            logf(Level::Warning, "picture %d runs to the end of window %d, the last window with film; it may go on "
                 "past what the scanner can reach (kept up to %.1f mm past that window's end)", pic.number,
                 parts.back().window, strip::LAST_WINDOW_LIMIT * u);
        else if (parts.back().cut_end)
            logf(Level::Warning, "picture %d: its end lies past what can be scanned and joined reliably (window %d "
                 "has no film, or can't be registered); the picture stops %.1f mm past window %d's end (up to %.1f mm "
                 "of the planned range, frame edge and margin, left out)", pic.number, parts.back().window + 1,
                 strip::LAST_WINDOW_LIMIT * u, parts.back().window, parts.back().cut_end * u);
        const Part* main = &parts[0];
        for (auto& p : parts)
            if (p.ymax - p.ymin > main->ymax - main->ymin) main = &p;
        auto [m0, m1] = metering_rows(lay, pic, *main);  // margins may hold empty gate
        ScanSettings ps = s;
        ps.frame = main->window;
        ps.ymin = m0;
        ps.ymax = m1;
        ps.ae = ps.aewb = false;
        std::string stage = strf("Picture %d (%zu of %zu)", pic.number, n + 1, todo.size());
        if (progress && !progress(stage + ": focusing and metering", double(n) / todo.size())) throw Cancelled();
        if (s.autofocus) {
            Geometry g0 = cs.geometry(ps);
            cs.autofocus(g0.focusx, g0.focusy);
        } else if (!j.focus) {
            cs.read_focus();
        }
        int focus = j.focus ? *j.focus : cs.focus;
        std::array<double, 3> exp;
        if (j.exposure) {
            exp = *j.exposure;
        } else if (j.meter) {
            MeterOptions m;
            m.balance = j.meter_balance.value_or(j.color);
            exp = meter_exposure(cs, ps, m);
        } else {
            exp = s.exposure_rgb;
        }
        exp = adjust_exposure(exp, j.exposure_ev);  // the survey keeps its own metering
        logf(Level::Info, "Picture %d: %zu part(s), focus %d, exposure R,G,B = %.0f, %.0f, %.0f", pic.number,
             parts.size(), focus, exp[0], exp[1], exp[2]);
        std::vector<std::pair<Part, Image>> pieces;
        Geometry g;
        for (size_t k = 0; k < parts.size(); k++) {
            const Part& part = parts[k];
            ScanSettings q = s;
            q.frame = part.window;
            q.ymin = part.ymin;
            q.ymax = part.ymax;
            q.autofocus = false;
            q.focus = focus;
            q.ae = q.aewb = false;
            q.exposure = 1.0;
            q.exposure_rgb = exp;
            Progress pp;
            if (progress)
                pp = [&](const std::string&, double f) {
                    double done = (k + std::max(f, 0.0)) / parts.size();
                    return progress(stage, (n + done) / todo.size());
                };
            Image img = read_scan(cs, q, &g, pp);
            pieces.push_back({part, std::move(img)});
        }
        Image img = join(std::move(pieces), g.pitchy, lay.window_height, g.pitchx);
        log_clipping(img);
        JobResult one;
        Progress sp;
        if (progress) sp = [&](const std::string& st, double) { return progress(stage + ": " + st, double(n + 1) / todo.size()); };
        save_scan(img, g, i, j, base + "_" + std::to_string(pic.number) + ext, one, sp);
        r.files.insert(r.files.end(), one.files.begin(), one.files.end());
        if (!one.show.empty()) r.show = one.show;
        r.width = one.width;
        r.height = one.height;
        r.film = one.film;
    }
    return r;
}

}  // namespace

JobResult run_strip(const OpenOptions& o, const ScanJob& j, const Progress& progress) {
    check_rotation(j.rotate);
    if (j.out.empty()) throw std::invalid_argument("strip needs an output file (.tif)");
    std::unique_ptr<KeepAwake> awake;
    if (!o.simulate) awake = std::make_unique<KeepAwake>("strip scan");
    auto cs = open_scanner(o);
    return strip_job(*cs, j, progress);
}

JobResult run_scan(const OpenOptions& o, const ScanJob& j, const Progress& progress) {
    check_rotation(j.rotate);
    if (j.out.empty()) throw std::invalid_argument("scan needs an output file (.tif)");
    std::unique_ptr<KeepAwake> awake;
    if (!o.simulate) awake = std::make_unique<KeepAwake>("scan");
    Image img;
    Geometry g;
    DeviceInfo info;
    {
        auto cs = open_scanner(o);
        if (!j.require_adapter.empty() && cs->info.adapter != j.require_adapter) {
            const char* want = adapter_description(j.require_adapter, cs->info.model);
            throw std::runtime_error(strf("this scan needs the %s, but the scanner has %s",
                                          want ? want : j.require_adapter.c_str(),
                                          cs->info.adapter.empty() ? "no adapter" : ("the " + cs->info.adapter_desc()).c_str()));
        }
        // With the SA-21 a single window cuts pictures in two (they straddle windows on the
        // real scanner), so a scan scans whole pictures unless a window was named.
        if (cs->info.is_strip_adapter() && !j.frame && j.frame_shift_mm == 0.0) {
            if (j.ae || j.aewb)
                throw std::invalid_argument("the scanner's auto-exposure isn't available for strips; drop it or "
                                            "name a window");
            logf(Level::Info, "SA-21 strip adapter detected: scanning every picture on the strip (name a frame "
                 "number for one raw window).");
            return strip_job(*cs, j, progress);
        }
        ScanSettings s = settings_for(j);
        img = cs::run_scan(*cs, s, run_options_for(j), &g, progress);
        info = cs->info;
    }
    JobResult r;
    save_scan(img, g, info, j, j.out, r, progress);
    return r;
}

MediaState check_media(const OpenOptions& o) {
    OpenOptions q = o;
    q.quiet = true;
    auto cs = connect_scanner(q);
    MediaState m;
    m.film = cs->film_present();
    try {
        m.adapter = cs->query_adapter();
    } catch (const CoolscanError& e) {
        logf(Level::Debug, "adapter: page 0x01 unreadable (%s)", e.what());
    }
    return m;
}

}  // namespace cs
