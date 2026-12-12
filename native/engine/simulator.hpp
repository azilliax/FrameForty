// SPDX-License-Identifier: GPL-2.0-only
// A simulated LS-40 that speaks the USB framing, for testing without hardware. A port of
// coolscan/simulator.py: strict (an out-of-sequence transfer throws), and its synthetic
// slide is the same as the Python one, so the two engines can be compared byte for byte.
// The SA-21 strip model isn't ported yet.
#pragma once

#include <array>
#include <map>
#include <optional>
#include <vector>

#include "transport.hpp"

namespace cs {

struct SimulatorError : std::logic_error {
    using std::logic_error::logic_error;
};

struct SimOptions {
    bool film = true;
    int n_frames = 1;
    int busy_polls = 2;
    double brightness = 1.0;
    std::array<double, 3> channel_gain{1.0, 1.0, 1.0};
    std::optional<int> film_frames;   // strip adapter: frames that have film (none = all)
    bool past_end_black = false;      // false: "no film" after SCAN (real LS-40 + SA-21), true: black image
    std::optional<size_t> burst;      // max bytes per USB read of image data (real firmware: 4094)
    std::string adapter;              // "" = "6Strip" if n_frames > 1, else "Mount"
};

class SimulatedLS40 : public Transport {
public:
    static constexpr int RES_MAX = 2900, RES_MIN = 145, BOUNDARY_X = 2900, BOUNDARY_Y = 4250, MAXBITS = 12;

    explicit SimulatedLS40(SimOptions o = {});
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
