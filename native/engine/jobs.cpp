// SPDX-License-Identifier: GPL-2.0-only
#include "jobs.hpp"

#include "awake.hpp"
#include "fileio.hpp"
#include "process.hpp"

namespace cs {

std::string path_stem(const std::string& path) {
    size_t dot = path.find_last_of('.'), slash = path.find_last_of('/');
    return dot == std::string::npos || (slash != std::string::npos && dot < slash) ? path : path.substr(0, dot);
}

void check_rotation(int r) {
    if (r != 0 && r != 90 && r != 180 && r != 270) throw std::invalid_argument("rotation must be 0, 90, 180 or 270");
}

namespace {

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

RunOptions run_options_for(const ScanJob& j) {
    RunOptions r;
    r.meter = j.meter && !j.exposure;
    r.meter_balance = j.meter_balance;
    r.color = j.color;
    r.depth = j.depth;
    return r;
}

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

JobResult run_preview(const OpenOptions& o, const ScanJob& j, const Progress& progress) {
    check_rotation(j.rotate);
    if (j.out.empty()) throw std::invalid_argument("preview needs an output file (.png)");
    std::unique_ptr<KeepAwake> awake;
    if (!o.simulate) awake = std::make_unique<KeepAwake>("preview");
    Image img;
    {
        auto cs = open_scanner(o);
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
        if (cs->info.is_strip_adapter() && !j.frame && j.frame_shift_mm == 0.0)
            throw std::runtime_error("SA-21 strip adapter: whole-strip scanning isn't in the native engine yet. "
                                     "Scan one window with a frame number, or use the Python app for strips.");
        ScanSettings s = settings_for(j);
        img = cs::run_scan(*cs, s, run_options_for(j), &g, progress);
        info = cs->info;
    }
    JobResult r;
    Image rgb = rotate_cw(img.channels(0, 3), j.rotate);
    Image ir_img;
    if (img.c == 4) ir_img = rotate_cw(img.channels(3, 1), j.rotate);
    Film film = resolve_film(j.negative, rgb);
    r.film = film_name(film);
    const char* film_desc = film == Film::Colour ? NEGATIVE_DESC : film == Film::BW ? BW_DESC : "positive";
    std::string desc = strf("%s %s fw %s; %d dpi; %d-bit; %s; exposure %s", info.vendor.c_str(),
                            info.product.c_str(), info.revision.c_str(), g.real_resx, g.real_depth, film_desc,
                            exposure_repr(g).c_str());
    write_tiff(j.out, rgb, {desc, g.real_resx, {}});
    logf(Level::Info, "Saved scan: %s (%d x %d, %s)", j.out.c_str(), rgb.w, rgb.h, rgb.bits == 16 ? "uint16" : "uint8");
    r.files.push_back(j.out);
    r.width = rgb.w;
    r.height = rgb.h;
    if (img.c == 4) {
        std::string ir_path = path_stem(j.out) + "_ir.tif";
        write_tiff(ir_path, ir_img, {desc + "; infrared", g.real_resx, {}});
        logf(Level::Info, "Saved infrared: %s", ir_path.c_str());
        r.files.push_back(ir_path);
    }
    if (j.proof) {
        std::string proof = path_stem(j.out) + "_proof.png";
        write_png(proof, gamma_8bit(rgb));
        logf(Level::Info, "Saved quick-look proof: %s", proof.c_str());
        r.files.push_back(proof);
        r.show = proof;
    }
    if (j.dust || j.color || film != Film::Positive) {
        ProcessOptions o;
        o.dust = j.dust;
        o.color = j.color || film != Film::Positive;
        o.film = film;
        o.sensitivity = j.sensitivity;
        o.strength = j.strength;
        o.saturation = j.saturation;
        o.save_mask = j.save_mask;
        o.proof = j.proof;
        std::string show;
        auto files = process_and_save(rgb, img.c == 4 ? &ir_img : nullptr, path_stem(j.out) + "_final.tif", g.real_resx,
                                      desc, o, &show, progress);
        r.files.insert(r.files.end(), files.begin(), files.end());
        if (!show.empty()) r.show = show;
    }
    return r;
}

}  // namespace cs
