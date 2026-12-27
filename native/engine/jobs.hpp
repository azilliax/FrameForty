// SPDX-License-Identifier: GPL-2.0-only
// Whole jobs as the CLI and the app run them: preview, scan, eject, load, reset. Each one
// opens the scanner, does its work and closes it again, as the Python CLI does, so no
// other program is locked out between jobs.
#pragma once

#include <set>
#include <string>
#include <vector>

#include "session.hpp"

namespace cs {

// One preview or scan, as the CLI's options and the app's settings describe it.
struct ScanJob {
    bool preview = false;           // fast low-resolution 8-bit preview (PNG) instead of a scan
    std::optional<int> dpi;         // none: the maximum for scans, max/10 for previews
    std::optional<bool> negative;   // none: detect. Previews: the scanner inverts; scans stay
                                    // uninverted and NAME_final.tif is the converted positive
    int rotate = 0;                 // clockwise: 0, 90, 180, 270
    bool infrared = false;          // also capture the infrared channel (NAME_ir.tif); scans only
    std::optional<bool> autofocus;  // none: on for scans, off for previews
    std::optional<int> focus;       // explicit focus position (none: autofocus or as it is)
    std::optional<std::array<double, 3>> exposure;  // none: metered
    bool meter = true;              // meter from a quick low-resolution scan (skipped with `exposure`)
    std::optional<bool> meter_balance;  // meter each channel on its own; none: on with `color`
    double exposure_ev = 0.0;       // adjustment in stops on top of the metered (or given) exposure
    bool color = false;             // colour correction into NAME_final.tif (+ balanced metering)
    bool dust = false;              // dust removal into NAME_final.tif (implies infrared)
    // Dust sensitivity (above 1 catches fainter marks), colour midtone balance strength
    // (0 = levels only, 1 = full) and saturation (1 = unchanged): see ProcessOptions.
    double sensitivity = 1.0, strength = 1.0, saturation = 1.0;
    bool save_mask = false;         // also write the dust mask (NAME_final_mask.png)
    int depth = 0;                  // 0 = maximum, 8
    int samples = 1;                // multi-sampling passes (1, 2, 4, 8, 16)
    int frame = 0;                  // 0: default (1); strip windows
    double frame_shift_mm = 0.0;    // move the window along the strip (positive = later on it)
    bool ae = false, aewb = false;  // the scanner's own auto-exposure (with white balance)
    bool proof = false;             // also write an 8-bit PNG proof (NAME_proof.png)
    bool stretch = false;           // preview: auto-levels instead of a plain gamma
    std::string out;                // .png for previews, .tif for scans
    // Strips (SA-21; `scan` without a frame number scans whole pictures like `strip`):
    std::set<int> pictures;         // picture numbers to scan (empty: all)
    bool survey_only = false;       // only find the pictures (NAME_survey.png)
    std::optional<int> survey_dpi;  // resolution of the finding pass (default max/10)
    double margin_mm = 0.5;         // film kept beyond each end of a picture
    bool strip_preview = false;     // preview with the SA-21 and no frame: survey the whole strip
    // Scans that get processed (dust, colour, a negative): true keeps the raw scan as NAME.tif
    // (+ NAME_ir.tif, NAME_survey.png for strips) beside NAME_final.tif, as the Python tools
    // do; false saves only the finished picture, as NAME.tif.
    bool keep_raw = true;
    // Not empty: refuse to scan unless this adapter is in the scanner (batch scanning of
    // slides passes "Mount": the MA-20 on the LS-40, the MA-21 on the LS-50 and LS-5000),
    // so a strip in the SA-21 is never scanned by it.
    std::string require_adapter;
};

// What a job did.
struct JobResult {
    std::vector<std::string> files;  // everything written, in order
    std::string show;                // the best picture to show (preview or proof)
    std::string film;                // scans: "positive", "colour" or "bw"
    int width = 0, height = 0;       // pixels of the (last) picture saved
};

// Throws std::invalid_argument unless `degrees` is 0, 90, 180 or 270.
void check_rotation(int degrees);
// A preview to j.out (.png); with the SA-21 and no frame named (strip_preview), the strip's
// survey instead.
JobResult run_preview(const OpenOptions& o, const ScanJob& j, const Progress& progress = nullptr);
// A scan to j.out (.tif) and, if processed, its finished picture; with the SA-21 and no
// frame named, every picture on the strip (run_strip).
JobResult run_scan(const OpenOptions& o, const ScanJob& j, const Progress& progress = nullptr);
// Whole pictures from a strip in the SA-21: NAME_1.tif, NAME_2.tif, ... and NAME_survey.png.
JobResult run_strip(const OpenOptions& o, const ScanJob& j, const Progress& progress = nullptr);

// What's in the scanner, asked quickly (no reservation, nothing logged at Info): for
// watching for a slide to be put in. `adapter` is the firmware's name ("Mount", "6Strip"),
// "" if the scanner didn't say.
struct MediaState {
    std::string adapter;
    bool film = false;
};
MediaState check_media(const OpenOptions& o);

std::string path_stem(const std::string& path);  // "a/b.tif" -> "a/b"

}  // namespace cs
