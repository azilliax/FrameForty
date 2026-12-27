// SPDX-License-Identifier: GPL-2.0-only
// The processing pipeline (ports of resolve_film, process_and_save and cmd_process in
// coolscan/cli.py): dust removal (infrared, or from the picture for B&W film), negative
// conversion, colour correction; written as NAME_final.tif next to the raw scan, or (the
// app's default, ScanJob::keep_raw off) as NAME.tif alone.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "negative.hpp"

namespace cs {

// Descriptions written into raw scans of negatives (scanned uninverted).
extern const char* NEGATIVE_DESC;  // "colour negative film, uninverted"
extern const char* BW_DESC;        // "black-and-white negative film, uninverted"

// What to convert: from the choice (true = negative, false = slide, none = detect), the
// scan's description, or the scan itself. Logs what was detected.
Film resolve_film(std::optional<bool> choice, const Image& rgb, const std::string& desc = "");

// What process_and_save() does; sensitivity, strength and saturation as in ScanJob.
struct ProcessOptions {
    bool dust = true, color = true;  // a negative is converted (with colour) even if color is off
    Film film = Film::Positive;
    double sensitivity = 1.0, strength = 1.0, saturation = 1.0;
    bool save_mask = false, proof = false;
};

// Dust removal and/or colour correction on a linear scan, written to `out_path` (16-bit
// sRGB with a profile when colour is on, greyscale for B&W, linear for dust only).
// Returns the files written; `show` gets the proof, if one was written.
std::vector<std::string> process_and_save(const Image& rgb, const Image* ir, const std::string& out_path, int dpi,
                                          const std::string& description, const ProcessOptions& o,
                                          std::string* show = nullptr, const Progress& progress = nullptr);

// `process` on a saved raw scan (the CLI's process command, the app's Process a Saved Scan).
struct ProcessJob {
    std::string input;              // a raw scan, NAME.tif
    std::string ir;                 // default NAME_ir.tif
    std::string out;                // default NAME_final.tif
    bool dust = true, color = true;
    std::optional<bool> negative;   // none: from the description, else detected
    double sensitivity = 1.0, strength = 1.0, saturation = 1.0;
    bool save_mask = false, proof = false;
};

// Process a saved raw scan. Throws std::invalid_argument for a request that can't be
// done (message for the user).
std::vector<std::string> process_file(const ProcessJob& j, std::string* show = nullptr, const Progress& progress = nullptr);

}  // namespace cs
