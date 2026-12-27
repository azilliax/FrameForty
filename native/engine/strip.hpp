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

// Tuning constants, the same as coolscan/strip.py's (see there for the measurements).
// Those in units were measured on a real LS-40 (1/2900 inch units) and may not hold for
// the LS-50 or LS-5000.
namespace strip {

// UNIFORM_STD: a survey row (8-bit, middle 80% of the width) whose standard deviation is
// below this is "uniform": a gap, clear base or empty gate. GATE_LEVEL: a uniform row at
// this fraction of the empty gate's brightness or more is gate.
constexpr double UNIFORM_STD = 3.0, GATE_LEVEL = 0.9;
// Black-and-white film only, whose gaps are too textured for UNIFORM_STD: a row is clear
// film if its 10th percentile is at least CLEAR_FRAC of the clearest film's and at least
// CLEAR_FLAT of its own 90th percentile. Film counts as black and white when its median
// chroma against the lamp is below MONO_CHROMA.
constexpr double CLEAR_FRAC = 0.8, CLEAR_FLAT = 0.8, MONO_CHROMA = 0.12;
// Uniform runs shorter than MIN_GAP_MM inside a picture are ignored; non-uniform runs
// shorter than MIN_PICTURE_MM aren't pictures; one longer than LONG_PICTURE_MM is
// probably two pictures with no visible gap (warned about).
constexpr double MIN_GAP_MM = 0.5, MIN_PICTURE_MM = 20.0, LONG_PICTURE_MM = 45.0;
// Window 1 / 2 overlap on the survey: searched from MIN_OVERLAP_MM, accepted at a
// correlation of OVERLAP_MIN_SCORE or more.
constexpr double MIN_OVERLAP_MM = 1.0, OVERLAP_MIN_SCORE = 0.95;
// Measuring an overlap on film grain at full resolution (measure_overlap): how far into
// the earlier window to look (units, 6 mm on the LS-40), the rows (units) of the later
// window per block looked for, and the central columns used (for speed).
constexpr int OVERLAP12_MAX = 685, FINE_BLOCK = 40, FINE_COLUMNS = 1200;
constexpr double FINE_MIN_SCORE = 0.5;  // grain correlation needed to accept that measurement
// The window that isn't placed like the ones before it and is located by measurement
// (window 5 on the LS-40's SA-21; strip.py's LOCATE_WINDOWS).
constexpr int LOCATE_WINDOW = 5;
// Units: how far a part that runs to its window's end is extended past it (a window still
// captures film ~55-68 units past its end on the LS-40), the uncertainty of the join after
// such a part, and how far the strip may move sideways between windows.
constexpr int END_EXTENSION = 48, EXTENSION_TOLERANCE = 16, SIDEWAYS_TOLERANCE = 24;
// Units: how much windows 3, 4, ... overlap the previous one (LS-40), and how far past a
// window's end a picture is taken when the next window can't be used.
constexpr int WINDOW_OVERLAP = 18, LAST_WINDOW_LIMIT = 72;
// END_FALLOFF: light lost per unit past a window's nominal end (LS-40), undone on rows no
// other window covers. JOIN_MIN_SCORE: band-passed correlation below which a join uses
// the predicted overlap instead of the registered one.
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

// A picture found on the strip: units along the strip.
struct Picture {
    int number = 0, start = 0, end = 0;  // end exclusive
    double length_mm(double unit_mm) const { return (end - start) * unit_mm; }
};

// One scan of a picture: the rows of one window it touches.
struct Part {
    int window = 0;
    int ymin = 0, ymax = 0;  // units, relative to the window's own start (ymax inclusive)
    int start = 0;           // units along the strip
    bool reg = false;        // overlaps the previous part physically: join by correlation
    int tolerance = 0;       // units: how far off the predicted overlap may be
    int cut_end = 0;         // units of the planned range left out at the end
    bool open_end = false;   // the picture may go on past the last window with film
};

// What the survey found: the windows, where they lie along the strip, and the pictures.
struct Layout {
    std::vector<SurveyWindow> windows;
    int window_height = 0;  // units
    int overlap12 = 0;      // units window 1 overlaps window 2 (0 = none found)
    std::vector<Picture> pictures;
    bool overlap12_known = true;  // false: not measurable, window 2 assumed to follow window 1
    std::map<int, int> starts;  // measured starts (units) of windows 3, ...
    std::set<int> unlocated;    // windows whose position couldn't be measured
    double gate_level = 0.0;    // survey brightness (8-bit) of the empty gate; 0 if not known
    bool monochrome = false;    // black-and-white film
    std::optional<int> last_window;  // window where the survey found the strip's end

    const SurveyWindow* window(int k) const;  // nullptr if not surveyed
    int window_start(int k) const;            // units, also for windows not surveyed
};

// Survey analysis (8-bit gamma survey images).
// Rows uniform across the middle 80% of the width (gap, clear base, empty gate).
std::vector<bool> uniform_rows(const Image& img8, double std_limit = strip::UNIFORM_STD);
// [start, end) index runs where mask is true.
std::vector<std::pair<int, int>> runs(const std::vector<bool>& mask);
// Rows by which the end of `above` repeats at the start of `below`, and the best
// normalised correlation.
std::pair<int, double> find_overlap(const Image& above, const Image& below, int min_rows, int max_rows);
// Where the pictures are, from survey images of windows 1, 2, ... `overlap12` (units) if
// already measured, otherwise taken from the images (0, not known, if they don't show it).
Layout analyse(const std::vector<Image>& images, int window_height, int pitch, double unit_mm,
               std::optional<int> overlap12 = std::nullopt, bool overlap12_known = true,
               const std::map<int, int>& starts = {}, const std::set<int>& unlocated = {},
               std::optional<bool> mono = std::nullopt);

// Windows and rows to scan for one picture, `margin` units beyond each end. A part that
// overlaps what the previous one covers starts `register_rows` units early so the join
// can be registered; `pitch` (units per row of the scan) puts the rows on both sides of an
// end-to-end join on one grid.
std::vector<Part> plan(const Layout& lay, const Picture& pic, int margin, int register_rows, int pitch = 1);
// Rows (ymin, ymax, window units) of `part` to meter `pic` on: no empty gate.
std::pair<int, int> metering_rows(const Layout& lay, const Picture& pic, const Part& part);

// `next` row 0 is `prev` row prev.h - overlap, shifted dx pixels sideways; score is the
// band-passed correlation, -1 if the overlap was too small to try.
struct Registration {
    int overlap = 0, dx = 0;
    double score = -1.0;
};
// How the start of `next` lies on the end of `prev` (rows of overlap and sideways shift),
// searching `pred` +- `search` rows and +- `xsearch` pixels.
Registration register_parts(const Image& prev, const Image& next, int pred, int search, int xsearch);
// First row of trailing smear (repeats of the last line), searching back to row `first`;
// img.h if none.
int smear_start(const Image& img, int first);

struct JoinInfo {
    std::vector<std::pair<int, int>> rows;  // (first, stop) rows used from each part
    std::vector<int> dx;                    // each part's column offset against the first
    std::pair<int, int> cols;               // first-part columns kept
};
// Join scanned parts (rows at `pitch` units) into one picture: registered on their
// overlaps, each window's rows taken up to its nominal end where the next one covers the
// film, rows past an end brightened to undo the light lost there, cropped to the columns
// every part covers.
Image join(std::vector<std::pair<Part, Image>> pieces, int pitch, int window_height, int pitch_x = 0,
           JoinInfo* info = nullptr);

// Quick previews of every window with one exposure, then analyse(). Measures the window
// 1/2 overlap (and window 5's start) at full resolution where the survey can't. Stops at
// the first window with no film or the first that ends in empty gate.
Layout survey(Coolscan& cs, const ScanSettings& base, std::optional<int> dpi = std::nullopt,
              const Progress& progress = nullptr);

// The survey windows side by side, for a quick look.
Image survey_montage(const Layout& lay);

}  // namespace cs
