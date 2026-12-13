// SPDX-License-Identifier: GPL-2.0-only
// Whole pictures from a film strip (SA-21) by joining scan windows: a port of
// coolscan/strip.py, whose header and comments give the real measurements behind every
// rule here. In short: the scanner scans a strip in fixed windows that don't line up
// with the pictures, so a quick survey of every window finds the pictures, each picture
// is scanned as one part per window it touches (same exposure and focus), and the parts
// are registered on their overlap (rows and sideways shift) and joined.
//
// Positions are scanner units (1/2900 inch on the LS-40) along the strip, 0 at the start
// of window 1.
#pragma once

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "protocol.hpp"
#include "session.hpp"

namespace cs {

namespace strip {

constexpr double UNIFORM_STD = 3.0, GATE_LEVEL = 0.9;
constexpr double CLEAR_FRAC = 0.8, CLEAR_FLAT = 0.8, MONO_CHROMA = 0.12;
constexpr double MIN_GAP_MM = 0.5, MIN_PICTURE_MM = 20.0, LONG_PICTURE_MM = 45.0;
constexpr double MIN_OVERLAP_MM = 1.0, OVERLAP_MIN_SCORE = 0.95;
constexpr int OVERLAP12_MAX = 685, FINE_BLOCK = 40, FINE_COLUMNS = 1200;
constexpr double FINE_MIN_SCORE = 0.5;
constexpr int LOCATE_WINDOW = 5;
constexpr int END_EXTENSION = 48, EXTENSION_TOLERANCE = 16, SIDEWAYS_TOLERANCE = 24;
constexpr int WINDOW_OVERLAP = 18, LAST_WINDOW_LIMIT = 72;
constexpr double END_FALLOFF = 0.0006, JOIN_MIN_SCORE = 0.3;
constexpr double FLAT_DETAIL = 1e-6;  // RMS detail below this: nothing to register on

}  // namespace strip

struct SurveyWindow {
    int index = 0;   // window ("frame") number, 1-based
    int start = 0;   // position of its first row along the strip (units)
    int pitch = 10;  // units per survey row
    Image image;     // 8-bit gamma-encoded RGB survey image
    int end() const { return start + image.h * pitch; }
};

struct Picture {
    int number = 0, start = 0, end = 0;  // end exclusive
    double length_mm(double unit_mm) const { return (end - start) * unit_mm; }
};

struct Part {
    int window = 0;
    int ymin = 0, ymax = 0;  // units, relative to the window's own start (ymax inclusive)
    int start = 0;           // units along the strip
    bool reg = false;        // overlaps the previous part physically: join by correlation
    int tolerance = 0;       // units: how far off the predicted overlap may be
    int cut_end = 0;         // units of the planned range left out at the end
    bool open_end = false;   // the picture may go on past the last window with film
};

struct Layout {
    std::vector<SurveyWindow> windows;
    int window_height = 0;
    int overlap12 = 0;
    std::vector<Picture> pictures;
    bool overlap12_known = true;
    std::map<int, int> starts;  // measured starts (units) of windows 3, ...
    std::set<int> unlocated;    // windows whose position couldn't be measured
    double gate_level = 0.0;
    bool monochrome = false;
    std::optional<int> last_window;  // window where the survey found the strip's end

    const SurveyWindow* window(int k) const;
    int window_start(int k) const;
};

// Survey analysis (8-bit gamma survey images).
std::vector<bool> uniform_rows(const Image& img8, double std_limit = strip::UNIFORM_STD);
std::vector<std::pair<int, int>> runs(const std::vector<bool>& mask);
std::pair<int, double> find_overlap(const Image& above, const Image& below, int min_rows, int max_rows);
Layout analyse(const std::vector<Image>& images, int window_height, int pitch, double unit_mm,
               std::optional<int> overlap12 = std::nullopt, bool overlap12_known = true,
               const std::map<int, int>& starts = {}, const std::set<int>& unlocated = {},
               std::optional<bool> mono = std::nullopt);

// Windows and rows to scan for one picture, `margin` units beyond each end.
std::vector<Part> plan(const Layout& lay, const Picture& pic, int margin, int register_rows, int pitch = 1);
// Rows (ymin, ymax, window units) of `part` to meter `pic` on: no empty gate.
std::pair<int, int> metering_rows(const Layout& lay, const Picture& pic, const Part& part);

struct Registration {
    int overlap = 0, dx = 0;
    double score = -1.0;
};
// How the start of `next` lies on the end of `prev` (rows of overlap and sideways shift).
Registration register_parts(const Image& prev, const Image& next, int pred, int search, int xsearch);
// First row of trailing smear (repeats of the last line), searching back to row `first`.
int smear_start(const Image& img, int first);

struct JoinInfo {
    std::vector<std::pair<int, int>> rows;  // (first, stop) rows used from each part
    std::vector<int> dx;                    // each part's column offset against the first
    std::pair<int, int> cols;               // first-part columns kept
};
// Join scanned parts (rows at `pitch` units) into one picture.
Image join(std::vector<std::pair<Part, Image>> pieces, int pitch, int window_height, int pitch_x = 0,
           JoinInfo* info = nullptr);

// Quick previews of every window with one exposure, then analyse(). Measures the window
// 1/2 overlap (and window 5's start) at full resolution where the survey can't.
Layout survey(Coolscan& cs, const ScanSettings& base, std::optional<int> dpi = std::nullopt,
              const Progress& progress = nullptr);

// The survey windows side by side, for a quick look.
Image survey_montage(const Layout& lay);

}  // namespace cs
