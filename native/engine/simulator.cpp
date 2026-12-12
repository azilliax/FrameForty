// SPDX-License-Identifier: GPL-2.0-only
#include "simulator.hpp"

#include <algorithm>
#include <cmath>

namespace cs {

namespace {
bool data_in_op(int op) { return op == 0x12 || op == 0x25 || op == 0x28 || op == 0xE1; }
bool data_out_op(int op) { return op == 0x15 || op == 0x24 || op == 0x2A || op == 0xE0 || op == 0x1B; }
int sim_cdb_len(int op) {
    switch (op) {
        case 0x00: case 0x12: case 0x15: case 0x16: case 0x17: case 0x1B: case 0xC0: case 0xC1: return 6;
        case 0x24: case 0x25: case 0x28: case 0x2A: case 0xE0: case 0xE1: return 10;
        default: return 0;
    }
}
uint32_t len24(const Bytes& c) { return uint32_t(c[6]) << 16 | uint32_t(c[7]) << 8 | c[8]; }
const uint32_t DEFAULT_EXPOSURE[4] = {0, 120000, 120000, 100000};
}  // namespace

SimulatedLS40::SimulatedLS40(SimOptions o) : o_(std::move(o)) {
    if (o_.adapter.empty()) o_.adapter = o_.n_frames > 1 ? "6Strip" : "Mount";
}

void SimulatedLS40::write(const Bytes& data) {
    if (state_ == St::Idle) {
        int op = data.empty() ? -1 : data[0];
        if (op < 0 || sim_cdb_len(op) != int(data.size())) throw SimulatorError("bad CDB " + hex(data));
        cdb_ = data;
        state_ = St::Cmd;
    } else if (state_ == St::Cmd) {
        if (data != Bytes{0xD0}) throw SimulatorError("expected phase check 0xd0, got " + hex(data));
        int op = cdb_[0];
        if (data_out_op(op)) phase_ = 2;
        else if (op == 0x28 && scan_failed_) phase_ = 1;  // real LS-40: straight to the error status
        else if (data_in_op(op)) phase_ = 3;
        else phase_ = 1;
        state_ = St::Phase;
    } else if (state_ == St::DataOut) {
        size_t exp = (cdb_[0] == 0x15 || cdb_[0] == 0x1B) ? cdb_[4] : len24(cdb_);
        if (data.size() != exp)
            throw SimulatorError(strf("opcode 0x%02x: data-out %zu bytes, expected %zu", cdb_[0], data.size(), exp));
        execute(cdb_, data);
        state_ = St::Status;
    } else {
        throw SimulatorError("unexpected write in state " + std::to_string(int(state_)) + ": " + hex(data, 16));
    }
}

Bytes SimulatedLS40::read(size_t size) {
    if (state_ == St::Phase) {
        if (size != 1) throw SimulatorError("phase read must be 1 byte");
        int p = phase_;
        if (p == 2) {
            state_ = St::DataOut;
        } else if (p == 3) {
            pending_in_ = execute(cdb_, {});
            pending_pos_ = 0;
            state_ = St::DataIn;
        } else {
            execute(cdb_, {});
            state_ = St::Status;
        }
        return {uint8_t(p)};
    }
    if (state_ == St::DataIn) {
        size_t want = pending_in_.size() - pending_pos_, n;
        if (cdb_[0] == 0x28) {
            if (!(size > 0 && size <= want)) throw SimulatorError(strf("READ: host asked %zu bytes, %zu left", size, want));
            n = std::min(size, o_.burst.value_or(size));
        } else {
            if (size != want)
                throw SimulatorError(strf("opcode 0x%02x: host asked %zu bytes, expected %zu", cdb_[0], size, want));
            n = size;
        }
        Bytes out(pending_in_.begin() + long(pending_pos_), pending_in_.begin() + long(pending_pos_ + n));
        pending_pos_ += n;
        if (pending_pos_ == pending_in_.size()) state_ = St::Status;
        return out;
    }
    if (state_ == St::Status) {
        if (size != 8) throw SimulatorError("status read must be 8 bytes");
        state_ = St::Idle;
        return {0, uint8_t(sense_[0]), uint8_t(sense_[1]), uint8_t(sense_[2]), uint8_t(sense_[3]), 0, 0, 0};
    }
    throw SimulatorError(strf("unexpected read of %zu in state %d", size, int(state_)));
}

Bytes SimulatedLS40::execute(const Bytes& cdb, const Bytes& data) {
    int op = cdb[0];
    ok();
    switch (op) {
        case 0x00:  // TEST UNIT READY
            if (!tur_queue_.empty()) {
                sense_ = tur_queue_.front();
                tur_queue_.erase(tur_queue_.begin());
            } else if (busy_ > 0) {
                busy_--;
                sense_ = {2, 0x04, 0x01, 0};
            } else if (!o_.film) {
                sense_ = {2, 0x3A, 0, nofilm_info_};
            }
            return {};
        case 0x12: {
            if (cdb[1] & 1) {
                Bytes p = inquiry_page(cdb[2]);
                p.resize(std::min<size_t>(p.size(), cdb[4]));
                return p;
            }
            Bytes r(36, 0);
            auto put = [&](size_t at, const char* s) { std::copy(s, s + std::char_traits<char>::length(s), r.begin() + long(at)); };
            put(8, "Nikon   ");
            put(16, "LS-40 ED        ");
            put(32, "1.02");
            r.resize(std::min<size_t>(36, cdb[4]));
            return r;
        }
        case 0x15:
            if (data.size() != 20 || get16(&data[16]) != RES_MAX) throw SimulatorError("mode select: bad parameter list");
            return {};
        case 0x16: reserved = true; return {};
        case 0x17: reserved = false; return {};
        case 0xE0: {
            int sub = cdb[2];
            if (sub == 0xC1) {
                focus = int(get32(&data[1]));
            } else if (sub == 0xA0) {
                focus = 731;  // pretend autofocus found something
                busy_ = o_.busy_polls;
            } else if (sub == 0xD0 || sub == 0xD1 || sub == 0x80) {
                busy_ = o_.busy_polls;
                if (sub == 0xD0) {
                    o_.film = false;
                    nofilm_info_ = 1;
                    // Real LS-40 + SA-21 eject: 02-04-01 while moving, 06-28-00 once, then 02-3A-00-01.
                    tur_queue_.assign(size_t(o_.busy_polls), {2, 0x04, 0x01, 0});
                    tur_queue_.push_back({6, 0x28, 0x00, 0});
                    busy_ = 0;
                }
            }
            return {};
        }
        case 0xC1: return {};
        case 0xE1: {
            Bytes r(13, 0);
            r[1] = uint8_t(uint32_t(focus) >> 24); r[2] = uint8_t(focus >> 16); r[3] = uint8_t(focus >> 8); r[4] = uint8_t(focus);
            return r;
        }
        case 0x2A: {
            int dtc = cdb[2];
            if (dtc == 0x88) {
                size_t n = get16(&data[0]);
                if (n != data.size() || data[2] != o_.n_frames) throw SimulatorError("set boundary: bad length/frames");
                for (int k = 0; k < o_.n_frames; k++)
                    if (data[4 + 16 * size_t(k)] & 0x80) sense_ = {5, 0x26, 0x00, 0};  // negative start: 05-26-00
            } else if (dtc == 0x03) {
                if (data.size() != 2u * (1u << MAXBITS)) throw SimulatorError("LUT size mismatch");
            }
            return {};
        }
        case 0x24: {
            if (data.size() != 0x3A || data[7] != 0x32) throw SimulatorError("set window: bad descriptor");
            int color = data[8];
            Window w{int(get16(&data[10])), int(get16(&data[12])), int(get32(&data[14])), int(get32(&data[18])),
                     int(get32(&data[22])), int(get32(&data[26])), data[34], (data[48] >> 4) + 1, data[49] & 1,
                     data[50], get32(&data[54])};
            if (w.depth != 8 && w.depth != MAXBITS) throw SimulatorError(strf("unsupported depth %d", w.depth));
            if (w.x + w.w > BOUNDARY_X) throw SimulatorError("window exceeds boundary");
            windows_[color] = w;
            if (color != 9 && w.kind == 0x01) exposure_[color] = w.exposure;
            return {};
        }
        case 0x25: {
            int color = cdb[5];
            Bytes r(58, 0);
            if (color < 1 || color > 3) {  // real LS-40 behaviour
                sense_ = {5, 0x24, 0, 0};
                return r;
            }
            uint32_t e = exposure_[color];
            r[54] = uint8_t(e >> 24); r[55] = uint8_t(e >> 16); r[56] = uint8_t(e >> 8); r[57] = uint8_t(e);
            return r;
        }
        case 0x1B: {
            std::vector<int> colors(data.begin(), data.end());
            for (int c : colors)
                if (!windows_.count(c)) throw SimulatorError(strf("scan started without window for colour %d", c));
            const Window& w = windows_[colors[0]];
            if (w.kind == 0x20 || w.kind == 0x40) {  // auto-exposure pass
                exposure_[1] = 98000; exposure_[2] = 105000; exposure_[3] = 131000;
                return {};
            }
            // A window is placed and limited by the slot its start falls in.
            int frame = w.y / BOUNDARY_Y + 1;
            bool empty = o_.film_frames && frame > *o_.film_frames;
            if (empty && !o_.past_end_black) {
                tur_queue_ = {{2, 0x04, 0x01, 0}, {6, 0x3F, 0x03, 0}, {2, 0x3A, 0x00, 0x04}};
                scan_failed_ = true;
                scan_.reset();
                return {};
            }
            scan_failed_ = false;
            int pitch = RES_MAX / w.resx;
            scan_ = Scan{colors, w.w / pitch, w.h / pitch, w.depth, w.samples, 0, w.y, frame, RES_MAX / w.resy, empty};
            return {};
        }
        case 0x28:
            if (scan_failed_) {
                sense_ = {5, 0x2C, 0x00, 0};
                return {};
            }
            if (!scan_) throw SimulatorError("READ without an active scan");
            reads++;
            return make_lines(len24(cdb));
        case 0xC0: scan_.reset(); return {};
        default: throw SimulatorError(strf("unhandled opcode 0x%02x", op));
    }
}

Bytes SimulatedLS40::inquiry_page(int page) const {
    if (page == 0x00) {
        // Supported-page lists read from a real LS-40, firmware 1.05 (2026-12-11).
        static const std::vector<int> mount{0x00, 0x01, 0x40, 0x41, 0x50, 0x51, 0x60, 0x61, 0xC1, 0xD1, 0xE1, 0xF0, 0xF8, 0xFB, 0xFC};
        static const std::vector<int> strip{0x00, 0x01, 0x40, 0x41, 0x46, 0x50, 0x51, 0x60, 0x61, 0xC1, 0xD1, 0xE1, 0xF0, 0xF8, 0xE2, 0xFB, 0xFC};
        const auto& p = o_.adapter == "6Strip" ? strip : mount;
        Bytes r{0x06, 0x00, 0x00, uint8_t(p.size())};
        for (int v : p) r.push_back(uint8_t(v));
        return r;
    }
    if (page == 0x01) {  // 06 01 00 <n> <len> <name> 00, <len> counting the NUL
        Bytes name(o_.adapter.begin(), o_.adapter.end());
        name.push_back(0);
        Bytes r{0x06, 0x01, 0x00, uint8_t(name.size() + 1), uint8_t(name.size())};
        r.insert(r.end(), name.begin(), name.end());
        return r;
    }
    if (page != 0xC1) return Bytes(4, 0);
    Bytes r(90, 0);
    r[3] = uint8_t(r.size() - 4);
    auto w16 = [&](int o, uint32_t v) { r[size_t(o)] = uint8_t(v >> 8); r[size_t(o) + 1] = uint8_t(v); };
    auto w32 = [&](int o, uint32_t v) { w16(o, v >> 16); w16(o + 2, v & 0xFFFF); };
    w16(18, RES_MAX); w16(20, RES_MAX); w16(22, RES_MIN);
    w32(36, BOUNDARY_X);
    w16(40, RES_MAX); w16(42, RES_MAX); w16(44, RES_MIN);
    w32(58, BOUNDARY_Y);
    r[75] = uint8_t(o_.n_frames);
    w16(76, 0); w16(78, 1000);
    r[82] = MAXBITS;
    return r;
}

Bytes SimulatedLS40::make_lines(size_t nbytes) {
    Scan& s = *scan_;
    Bytes first = make_line();
    if (nbytes % first.size())
        throw SimulatorError(strf("READ asked for %zu bytes, not a whole number of %zu-byte lines", nbytes, first.size()));
    size_t count = nbytes / first.size();
    if (s.line - 1 + int(count) > s.height)
        throw SimulatorError(strf("READ of %zu lines from line %d runs past the image height %d", count, s.line - 1, s.height));
    Bytes out = first;
    out.reserve(nbytes);
    for (size_t i = 1; i < count; i++) {
        Bytes l = make_line();
        out.insert(out.end(), l.begin(), l.end());
    }
    return out;
}

Bytes SimulatedLS40::make_line() {
    Scan& s = *scan_;
    int W = s.width, depth = s.depth;
    int y = s.line++;
    double maxv = double((1 << depth) - 1);
    double fy = double(y) / std::max(1, s.height - 1);
    const double PI = 3.141592653589793;
    std::vector<std::vector<long>> planes;
    for (int c : s.colors) {
        std::vector<long> p(static_cast<size_t>(W), 0L);
        for (int x = 0; x < W; x++) {
            double v;
            if (s.empty) {
                v = 0.0;
            } else if (c == 9) {  // infrared: bright with a few dark "dust" spots
                v = 0.9;
                const double spots[2][3] = {{0.3, 0.3, 0.01}, {0.7, 0.6, 0.02}};
                for (auto& sp : spots)
                    if (std::hypot(double(x) / W - sp[0], fy - sp[1]) < sp[2]) v = 0.1;
            } else {
                int k = c - 1;
                v = 0.5 + 0.45 * std::sin(2 * PI * (double(x) / W * (k + 1) + fy));
                v = v * o_.brightness * o_.channel_gain[size_t(k)] * windows_[c].exposure / DEFAULT_EXPOSURE[c];
            }
            double r = std::nearbyint(v * maxv);  // numpy rounds half to even, as nearbyint does
            p[size_t(x)] = long(std::clamp(r, 0.0, maxv));
        }
        planes.push_back(std::move(p));
    }
    Bytes out;
    int odd = (depth == 8 && (W & 1)) ? 1 : 0;
    for (int smp = 0; smp < s.samples; smp++) {
        for (auto& p : planes) {
            if (depth == 8) {
                out.insert(out.end(), size_t(odd), 0);
                for (long v : p) out.push_back(uint8_t(v));
            } else {
                for (long v : p) { out.push_back(uint8_t(v >> 8)); out.push_back(uint8_t(v)); }
            }
        }
    }
    return out;
}

}  // namespace cs
