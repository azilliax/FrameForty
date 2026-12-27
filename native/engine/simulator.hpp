// SPDX-License-Identifier: GPL-2.0-only
// A simulated Coolscan that speaks the USB framing, for testing without hardware. A port of
// coolscan/simulator.py: strict (an out-of-sequence transfer throws), and its synthetic
// slide and strip are the same as the Python ones, so the two engines can be compared.
// It's an LS-40 unless SimOptions::model says otherwise; the LS-50 and LS-5000 are for
// testing that nothing assumes an LS-40, with slides only (see SimModel).
#pragma once

#include <array>
#include <map>
#include <optional>
#include <vector>

#include "transport.hpp"

namespace cs {

// The host broke the protocol (a transfer out of sequence or of the wrong size), or sent
// something the simulator doesn't handle.
struct SimulatorError : std::logic_error {
    using std::logic_error::logic_error;
};

// numpy's default_rng(seed) (SeedSequence + PCG64), to draw the same random numbers as
// the Python simulator.
class NumpyRandom {
public:
    explicit NumpyRandom(uint32_t seed);
    uint64_t next64();
    double next_double();  // [0, 1)
    double uniform(double lo, double hi) { return lo + (hi - lo) * next_double(); }

    // Unsigned 128-bit arithmetic modulo 2^128, written out because MSVC has no __uint128_t.
    struct U128 {
        uint64_t hi = 0, lo = 0;
    };

private:
    void step();
    U128 state_, inc_;
};

// A physical film strip in the SA-21 (port of StripModel in coolscan/simulator.py, which
// documents the real measurements behind each number). Positions are scanner units along
// the strip from the start of window 1.
struct StripModel {
    int lead_gate = 150, lead_clear = 100, picture = 4060, gap = 170, n_pictures = 4;
    int last_picture = 4010;  // 0 = like the others
    int trail_clear = 100, overlap12 = 134;
    std::vector<int> window_gaps{-23, -12, 69, 0};
    std::vector<int> x_offsets{0, -5, -7, -10, -10, -10};
    double end_falloff = 0.0006;
    int width_units = 2900;
    bool mono = false;
    int slot_extra = 81;

    // "key=value,..." (lists as a:b:c), as the CLIs' hidden --sim-strip-opts takes.
    static StripModel parse(const std::string& opts);
    int film_end() const;                                    // where the film ends
    std::vector<std::pair<int, int>> picture_spans() const;  // [start, end) of each picture
    int window_start(int k, int height) const;  // where window k (from 1) starts, for slots of `height`
    int x_offset(int k) const;                  // window k's sideways shift, in scanner units
    double detail(double p, double xu) const;   // smooth random texture, -1 .. 1
    // Linear transmission at `p` and `x` (0 .. 1 across) for colour code `color`.
    double value(double p, double x, int color) const;

private:
    static constexpr int DETAIL_GRID = 30;
    mutable std::vector<double> grid_;
    mutable int gh_ = 0, gw_ = 0;
};

// What the simulator reports as the scanner. The LS-40's values are a real one's (firmware
// 1.05). The LS-50's and LS-5000's are Nikon's specifications (4000 dpi; 14- and 16-bit
// A/D converters), with the LS-40's frame scaled to 4000 dpi: no real one has been tried.
struct SimModel {
    const char* name;     // "LS-40", "LS-50", "LS-5000"
    const char* product;  // INQUIRY product field, as SANE's coolscan3 matches it
    int res_max, res_min, boundary_x, boundary_y, maxbits;
};
const SimModel* sim_model(const std::string& name);  // nullptr if unknown

struct SimOptions {
    std::string model = "LS-40";      // see SimModel; only the LS-40 takes the SA-21 (strip)
    bool film = true;                 // film or a slide in
    int n_frames = 1;
    int busy_polls = 2;               // TEST UNIT READYs answered "busy" after a mechanical command
    double brightness = 1.0;          // of the synthetic slide
    std::array<double, 3> channel_gain{1.0, 1.0, 1.0};
    std::optional<int> film_frames;   // strip adapter: frames that have film (none = all)
    bool past_end_black = false;      // false: "no film" after SCAN (real LS-40 + SA-21), true: black image
    std::optional<size_t> burst;      // max bytes per USB read of image data (real firmware: 4094)
    std::string adapter;              // "" = "6Strip" if n_frames > 1, else "Mount"
    std::optional<StripModel> strip;  // physical strip in the SA-21 (overrides film_frames)
};

// The simulated scanner, as a Transport: the protocol layer drives it as it would USB.
class SimulatedScanner : public Transport {
public:
    explicit SimulatedScanner(SimOptions o = {});
    void write(const Bytes& data) override;
    Bytes read(size_t size) override;

    int reads = 0;      // image READ commands, for tests
    int focus = 500;
    bool reserved = false;

private:
    struct Window {
        int resx, resy, x, y, w, h, depth, samples, positive, kind;
        uint32_t exposure;
    };
    struct Scan {
        std::vector<int> colors;
        int width, height, depth, samples, line, y0, frame, pitch_y;
        bool empty;
    };

    Bytes execute(const Bytes& cdb, const Bytes& data);
    Bytes inquiry_page(int page) const;
    Bytes make_lines(size_t nbytes);
    Bytes make_line();
    void ok() { sense_ = {0, 0, 0, 0}; }

    SimOptions o_;
    const SimModel& m_;  // after o_: made from it
    std::vector<std::array<int, 4>> tur_queue_;
    bool scan_failed_ = false;
    int nofilm_info_ = 0;
    int busy_ = 0;
    enum class St { Idle, Cmd, Phase, DataOut, DataIn, Status } state_ = St::Idle;
    Bytes cdb_, pending_in_;
    size_t pending_pos_ = 0;
    int phase_ = 0;
    std::array<int, 4> sense_{0, 0, 0, 0};
    std::map<int, Window> windows_;
    std::map<int, uint32_t> exposure_{{1, 120000}, {2, 120000}, {3, 100000}, {9, 0}};
    std::optional<Scan> scan_;
};

}  // namespace cs
