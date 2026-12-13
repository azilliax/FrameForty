// SPDX-License-Identifier: GPL-2.0-only
#include "process.hpp"

#include "color.hpp"
#include "dust.hpp"
#include "fileio.hpp"
#include "jobs.hpp"
#include "marks.hpp"

namespace cs {

const char* NEGATIVE_DESC = "colour negative film, uninverted";
const char* BW_DESC = "black-and-white negative film, uninverted";

namespace {

bool exists(const std::string& p) { return file_exists(p); }

std::string extension(const std::string& path) {
    std::string stem = path_stem(path);
    return path.size() > stem.size() ? path.substr(stem.size()) : std::string(".tif");
}

void step(const Progress& progress, const char* stage) {
    if (progress && !progress(stage, -1)) throw Cancelled();
}

}  // namespace

Film resolve_film(std::optional<bool> choice, const Image& rgb, const std::string& desc) {
    if (choice && !*choice) return Film::Positive;
    if (desc.find(BW_DESC) != std::string::npos) return Film::BW;
    if (desc.find(NEGATIVE_DESC) != std::string::npos) return Film::Colour;
    std::string why;
    Film kind = film_type(rgb, &why);
    if (choice && *choice) return kind == Film::BW ? Film::BW : Film::Colour;
    if (kind == Film::Colour)
        logf(Level::Info, "Colour negative film detected (%s): converting to a positive (--positive turns this off)",
             why.c_str());
    else if (kind == Film::BW)
        logf(Level::Info, "Black-and-white negative film detected (%s): converting to a greyscale positive "
             "(--positive turns this off)", why.c_str());
    else
        logf(Level::Debug, "positive film (%s)", why.c_str());
    return kind;
}

std::vector<std::string> process_and_save(const Image& rgb, const Image* ir, const std::string& out_path, int dpi,
                                          const std::string& description, const ProcessOptions& o,
                                          std::string* show, const Progress& progress) {
    std::vector<std::string> files;
    std::string base = path_stem(out_path);
    Image img = rgb;
    std::vector<std::string> notes;
    Mask mask;
    bool have_mask = false;
    if (o.dust && o.film == Film::BW) {
        // Silver blocks infrared just as it blocks light: the IR shows the picture, so
        // marks are found in the picture itself.
        step(progress, "Removing dust and scratches");
        MarkResult m;
        img = remove_marks(img, MarkParams::for_sensitivity(o.sensitivity), &m);
        mask = m.mask;
        have_mask = true;
        notes.push_back("dust and scratches removed without infrared: " + m.describe());
        logf(Level::Info, "Dust and scratch removal (from the picture: infrared can't be used on black-and-white "
             "film): %s in %.1f s", m.describe().c_str(), m.seconds);
    } else if (o.dust) {
        if (!ir) throw std::invalid_argument("dust removal needs the infrared channel");
        step(progress, "Removing dust");
        double t0 = now_s();
        DustResult d;
        img = remove_dust(img, *ir, DustParams::for_sensitivity(o.sensitivity), &d);
        mask = d.mask;
        have_mask = true;
        notes.push_back("infrared dust removal");
        logf(Level::Info, "Dust removal: %.2f%% of the film area corrected in %.1f s", d.fraction() * 100, now_s() - t0);
    }
    bool color = o.color || o.film != Film::Positive;
    Image final_img = img;
    Bytes icc;
    if (color) {
        FImage lin;
        if (o.film != Film::Positive) {
            step(progress, "Converting the negative");
            double t0 = now_s();
            NegativeResult n;
            lin = invert_negative(img, o.film == Film::BW, &n);
            notes.push_back("negative converted: " + n.describe());
            logf(Level::Info, "Negative conversion: %s (%.1f s)", n.describe().c_str(), now_s() - t0);
        } else {
            lin = to_float(img);
        }
        step(progress, "Correcting colour");
        double t0 = now_s();
        ColorParams cp;
        cp.strength = o.film == Film::BW ? 0.0 : o.strength;
        cp.saturation = o.saturation;
        ColorResult cr;
        final_img = correct_color(lin, o.film == Film::BW ? nullptr : ir, cp, &cr);
        icc = srgb_icc_profile();
        if (o.film == Film::BW) {  // greyscale: the three channels are the same
            final_img = final_img.channels(1, 1);
            icc.clear();
        }
        notes.push_back("colour correction: " + cr.describe() + "; sRGB");
        logf(Level::Info, "Colour correction: %s (%.1f s)", cr.describe().c_str(), now_s() - t0);
    }
    std::string desc = description;
    for (auto& n : notes) desc += (desc.empty() ? "" : "; ") + n;
    step(progress, "Saving");
    write_tiff(out_path, final_img, {desc, dpi, icc});
    files.push_back(out_path);
    logf(Level::Info, "Saved processed scan: %s%s", out_path.c_str(),
         o.film == Film::BW ? " (greyscale)" : color ? " (sRGB)" : " (linear)");
    if (o.save_mask && have_mask) {
        Image m8(mask.h, mask.w, 1, 8);
        for (size_t i = 0; i < mask.size(); i++) m8.px[i] = mask.v[i] ? 255 : 0;
        std::string mp = base + "_mask.png";
        write_png(mp, m8);
        files.push_back(mp);
        logf(Level::Info, "Saved dust mask: %s", mp.c_str());
    }
    if (o.proof) {
        std::string pp = base + "_proof.png";
        Image p8;
        if (color) {
            p8 = Image(final_img.h, final_img.w, final_img.c, 8);
            uint32_t full = uint32_t(final_img.full());
            for (size_t i = 0; i < p8.px.size(); i++) p8.px[i] = uint16_t(uint32_t(final_img.px[i]) * 255 / full);
        } else {
            p8 = gamma_8bit(final_img);
        }
        write_png(pp, p8);
        files.push_back(pp);
        if (show) *show = pp;
        logf(Level::Info, "Saved quick-look proof: %s", pp.c_str());
    }
    return files;
}

std::vector<std::string> process_file(const ProcessJob& j, std::string* show, const Progress& progress) {
    if (!j.dust && !j.color) throw std::invalid_argument("nothing to do (both --no-dust and --no-color given)");
    std::string base = path_stem(j.input), ext = extension(j.input);
    step(progress, "Reading");
    TiffMeta meta;
    Image rgb = read_tiff(j.input, &meta);
    if (rgb.c < 3) throw std::invalid_argument(j.input + " is not an RGB image");
    if (rgb.c > 3) rgb = rgb.channels(0, 3);
    std::string ir_path = j.ir.empty() ? base + "_ir" + ext : j.ir;
    Image ir;
    bool have_ir = false;
    if (exists(ir_path)) {
        ir = read_tiff(ir_path);
        if (ir.c > 1) ir = ir.channels(0, 1);
        if (ir.h != rgb.h || ir.w != rgb.w)
            throw std::invalid_argument(strf("image %dx%d and infrared %dx%d differ in size", rgb.w, rgb.h, ir.w, ir.h));
        have_ir = true;
    }
    bool ir_missing = !have_ir && j.dust;
    std::string out = j.out.empty() ? base + "_final" + ext : j.out;
    std::string desc = meta.description;
    if (!desc.empty() && desc[0] == '{') desc.clear();  // tifffile's own JSON shape, not a description
    // A finished picture (FrameForty can save only that, as NAME.tif) must not be processed
    // again: a negative would be converted twice.
    for (const char* mark : {"infrared dust removal", "dust and scratches removed without infrared",
                             "negative converted:", "colour correction:"})
        if (desc.find(mark) != std::string::npos)
            throw std::invalid_argument(j.input + " is already a finished picture (" + mark +
                                        "); process works on a raw scan. Keep the raw scan when scanning (the "
                                        "app's \"Also Keep Raw Scans\") to process it again later");
    std::optional<bool> negative = j.negative;
    if (!negative && !j.color) negative = false;  // --no-color: leave a negative as it is
    if (!negative && desc.find("; negative;") != std::string::npos) negative = false;  // inverted by the scanner
    // ("positive" in descriptions from before 2026-12-12 only meant "not --negative")
    Film film = resolve_film(negative, rgb, desc);
    if (ir_missing && film != Film::BW)  // (black-and-white film doesn't use infrared)
        throw std::invalid_argument("infrared file " + ir_path +
                                    " not found (scan with --infrared, pass --ir, or use --no-dust)");
    if ((j.color || film != Film::Positive) && desc.find("; negative;") != std::string::npos)
        throw std::invalid_argument("this scan was inverted by the scanner (older versions of this app); it can't be "
                                    "converted again (use --no-color)");
    if (film != Film::Positive && !j.color)
        throw std::invalid_argument("a negative is always converted with colour correction (drop --no-color)");
    ProcessOptions o;
    o.dust = j.dust;
    o.color = j.color;
    o.film = film;
    o.sensitivity = j.sensitivity;
    o.strength = j.strength;
    o.saturation = j.saturation;
    o.save_mask = j.save_mask;
    o.proof = j.proof;
    return process_and_save(rgb, have_ir ? &ir : nullptr, out, meta.dpi, desc, o, show, progress);
}

}  // namespace cs
