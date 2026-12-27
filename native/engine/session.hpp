// SPDX-License-Identifier: GPL-2.0-only
// Scanning sessions: opening the scanner (real or simulated), metering, reading a scan
// with progress and a clean cancel. Ports of open_scanner / run_scan / read_scan in
// coolscan/cli.py and coolscan/metering.py.
#pragma once

#include <memory>

#include "image.hpp"
#include "protocol.hpp"
#include "simulator.hpp"

namespace cs {

struct OpenOptions {
    bool simulate = false;           // the simulated scanner (`sim`) instead of USB
    SimOptions sim;
    bool trace = false;              // log every USB transfer (Debug level)
    std::optional<int> read_kb;      // KiB per image READ (0 = one line per READ)
    std::optional<int> frame_offset; // experimental strip window spacing
    bool quiet = false;              // don't log which scanner is used (status polls)
};

// Connects and runs Coolscan::open (INQUIRY, adapter, MODE SELECT, reservation): ready for
// any job. Throws DeviceNotFound, TransportError or CoolscanError.
std::unique_ptr<Coolscan> open_scanner(const OpenOptions& o);
// Only the connection: no INQUIRY, MODE SELECT or reservation (for quick status polls).
std::unique_ptr<Coolscan> connect_scanner(const OpenOptions& o);

// target: where the highlights go (share of full scale); pct: the percentile taken as the
// highlights; start_factor, max_factor: the first try's exposure and the most allowed, as
// factors on the base exposure; tries: quick scans before giving up.
struct MeterOptions {
    double target = 0.90, pct = 99.9, start_factor = 0.35, max_factor = 4.0;
    int tries = 4;
    bool balance = false;  // meter each channel on its own (used with colour correction)
};

// Exposure (R, G, B) that puts the frame's highlights at `target` of full scale, from a
// quick scan at minimum resolution. Without `balance` the R:G:B ratios are kept.
std::array<double, 3> meter_exposure(Coolscan& cs, const ScanSettings& base, const MeterOptions& m = {},
                                     const Progress& progress = nullptr);

// Start a scan and read the whole image (H x W x 3 or 4 with infrared). Calls `progress`
// as lines arrive; if it returns false the scan is stopped cleanly (CANCEL is sent
// between READs, so the scanner isn't left hung) and Cancelled is thrown.
Image read_scan(Coolscan& cs, ScanSettings& s, Geometry* g_out = nullptr, const Progress& progress = nullptr);

struct RunOptions {
    bool meter = true;                  // meter first (not with the scanner's ae / aewb)
    std::optional<bool> meter_balance;  // none: on when colour correction is on
    bool color = false;                 // colour correction is on
    int depth = 0;                      // 0 = the scanner's maximum, 8 = 8-bit
    double exposure_ev = 0.0;           // adjustment in stops, after metering (or of a given exposure)
};

// Exposure adjusted by `ev` stops (x 2^ev on every channel, so the balance is kept). Logs it.
std::array<double, 3> adjust_exposure(const std::array<double, 3>& rgb, double ev);
void check_exposure_ev(double ev);  // -3 ... +3, else invalid_argument

// Log the share of clipped highlights (a warning above 0.5%).
void log_clipping(const Image& img);

// Meter (unless an exposure was given), scan, and warn about clipping / an empty frame.
Image run_scan(Coolscan& cs, ScanSettings& s, const RunOptions& r, Geometry* g_out = nullptr,
               const Progress& progress = nullptr);

}  // namespace cs
