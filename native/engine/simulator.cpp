// SPDX-License-Identifier: GPL-2.0-only
#include "simulator.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace cs {

namespace {
// Which commands have a data-in or data-out phase, and their CDB lengths, as on the real
// scanner (for the commands the protocol layer sends).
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
// By colour code (1 R, 2 G, 3 B; 10 ns units): the synthetic image is scaled by the window's
// exposure over these, so a longer exposure gives a brighter picture.
const uint32_t DEFAULT_EXPOSURE[4] = {0, 120000, 120000, 100000};
}  // namespace

const SimModel* sim_model(const std::string& name) {
    static const SimModel models[] = {
        {"LS-40", "LS-40 ED", 2900, 145, 2900, 4250, 12},
        {"LS-50", "LS-50 ED", 4000, 200, 4000, 5862, 14},
        {"LS-5000", "LS-5000 ED", 4000, 200, 4000, 5862, 16},
    };
    for (auto& m : models)
        if (name == m.name) return &m;
    return nullptr;
}

namespace {
const SimModel& model_or_throw(const SimOptions& o) {
    const SimModel* m = sim_model(o.model);
    if (!m) throw std::invalid_argument("unknown simulated scanner '" + o.model + "' (LS-40, LS-50 or LS-5000)");
    return *m;
}
}  // namespace

SimulatedScanner::SimulatedScanner(SimOptions o) : o_(std::move(o)), m_(model_or_throw(o_)) {
    if (o_.adapter.empty()) o_.adapter = (o_.n_frames > 1 || o_.strip) ? "6Strip" : "Mount";
    // The SA-21's slots, overlaps and end-of-strip behaviour were measured on a real LS-40;
    // nobody has measured them on the others, so the simulator doesn't make them up.
    if (std::string(m_.name) != "LS-40" && (o_.adapter != "Mount" || o_.n_frames > 1 || o_.strip))
        throw std::invalid_argument(std::string("the simulated ") + m_.name +
                                    " takes slides only: the SA-21 is simulated on the LS-40 alone");
}

void SimulatedScanner::write(const Bytes& data) {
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
        // 6-byte CDBs give the data length in byte 4, 10-byte ones in bytes 6-8.
        size_t exp = (cdb_[0] == 0x15 || cdb_[0] == 0x1B) ? cdb_[4] : len24(cdb_);
        if (data.size() != exp)
            throw SimulatorError(strf("opcode 0x%02x: data-out %zu bytes, expected %zu", cdb_[0], data.size(), exp));
        execute(cdb_, data);
        state_ = St::Status;
    } else {
        throw SimulatorError("unexpected write in state " + std::to_string(int(state_)) + ": " + hex(data, 16));
    }
}

Bytes SimulatedScanner::read(size_t size) {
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
            n = std::min(size, o_.burst.value_or(size));  // short reads, like the firmware's bursts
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

Bytes SimulatedScanner::execute(const Bytes& cdb, const Bytes& data) {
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
            {
                char product[17];
                std::snprintf(product, sizeof product, "%-16s", m_.product);
                put(16, product);
            }
            put(32, "1.02");
            r.resize(std::min<size_t>(36, cdb[4]));
            return r;
        }
        case 0x15:
            if (data.size() != 20 || int(get16(&data[16])) != m_.res_max) throw SimulatorError("mode select: bad parameter list");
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
                if (data.size() != 2u * (1u << m_.maxbits)) throw SimulatorError("LUT size mismatch");
            }
            return {};
        }
        case 0x24: {
            if (data.size() != 0x3A || data[7] != 0x32) throw SimulatorError("set window: bad descriptor");
            int color = data[8];
            Window w{int(get16(&data[10])), int(get16(&data[12])), int(get32(&data[14])), int(get32(&data[18])),
                     int(get32(&data[22])), int(get32(&data[26])), data[34], (data[48] >> 4) + 1, data[49] & 1,
                     data[50], get32(&data[54])};
            if (w.depth != 8 && w.depth != m_.maxbits) throw SimulatorError(strf("unsupported depth %d", w.depth));
            if (w.x + w.w > m_.boundary_x) throw SimulatorError("window exceeds boundary");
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
            int frame = w.y / m_.boundary_y + 1;
            bool empty = o_.film_frames && frame > *o_.film_frames;
            if (o_.strip) empty = o_.strip->window_start(frame, m_.boundary_y) >= o_.strip->film_end();
            if (empty && !o_.past_end_black) {
                tur_queue_ = {{2, 0x04, 0x01, 0}, {6, 0x3F, 0x03, 0}, {2, 0x3A, 0x00, 0x04}};
                scan_failed_ = true;
                scan_.reset();
                return {};
            }
            scan_failed_ = false;
            int pitch = m_.res_max / w.resx;
            scan_ = Scan{colors, w.w / pitch, w.h / pitch, w.depth, w.samples, 0, w.y, frame, m_.res_max / w.resy, empty};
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

Bytes SimulatedScanner::inquiry_page(int page) const {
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
    w16(18, m_.res_max); w16(20, m_.res_max); w16(22, m_.res_min);
    w32(36, m_.boundary_x);
    w16(40, m_.res_max); w16(42, m_.res_max); w16(44, m_.res_min);
    w32(58, m_.boundary_y);
    r[75] = uint8_t(o_.n_frames);
    w16(76, 0); w16(78, 1000);
    r[82] = m_.maxbits;
    return r;
}

Bytes SimulatedScanner::make_lines(size_t nbytes) {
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

Bytes SimulatedScanner::make_line() {
    Scan& s = *scan_;
    int W = s.width, depth = s.depth;
    int y = s.line++;
    double maxv = double((1 << depth) - 1);
    double fy = double(y) / std::max(1, s.height - 1);
    const double PI = 3.141592653589793;
    std::vector<std::vector<long>> planes;
    const StripModel* strip = o_.strip && !s.empty ? &*o_.strip : nullptr;
    double pos = 0, falloff = 1;
    if (strip) {
        // Position inside this window's slot; past what the slot captures the real
        // scanner repeats the last line.
        int local = s.y0 - (s.frame - 1) * m_.boundary_y + y * s.pitch_y;
        local = std::min(local, m_.boundary_y + strip->slot_extra - 1);
        pos = strip->window_start(s.frame, m_.boundary_y) + local;
        falloff = 1.0 - strip->end_falloff * std::max(0, local - m_.boundary_y + 1);
    }
    for (int c : s.colors) {
        std::vector<long> p(static_cast<size_t>(W), 0L);
        for (int x = 0; x < W; x++) {
            double v;
            if (s.empty) {
                v = 0.0;
            } else if (strip) {
                double fx = (x + 0.5) / W + double(strip->x_offset(s.frame)) / strip->width_units;
                v = strip->value(pos, fx, c) * falloff;
                if (c != 9) v = v * o_.channel_gain[size_t(c - 1)] * windows_[c].exposure / DEFAULT_EXPOSURE[c];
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

// ---------------------------------------------------------------- numpy's random numbers

namespace {

using U128 = NumpyRandom::U128;

U128 add128(U128 a, U128 b) {
    U128 r;
    r.lo = a.lo + b.lo;
    r.hi = a.hi + b.hi + (r.lo < a.lo ? 1 : 0);
    return r;
}

// The full 128-bit product of two 64-bit numbers, from 32-bit halves.
U128 mul64(uint64_t a, uint64_t b) {
    const uint64_t a0 = a & 0xffffffffu, a1 = a >> 32, b0 = b & 0xffffffffu, b1 = b >> 32;
    const uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    const uint64_t mid = (p00 >> 32) + (p01 & 0xffffffffu) + (p10 & 0xffffffffu);
    return U128{p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32), (mid << 32) | (p00 & 0xffffffffu)};
}

U128 mul128(U128 a, U128 b) {  // modulo 2^128
    U128 r = mul64(a.lo, b.lo);
    r.hi += a.lo * b.hi + a.hi * b.lo;
    return r;
}

}  // namespace

NumpyRandom::NumpyRandom(uint32_t seed) {
    // SeedSequence(seed).generate_state(4, uint64), then PCG64's seeding
    const uint32_t INIT_A = 0x43b0d7e5, MULT_A = 0x931e8875, INIT_B = 0x8b51f9dd, MULT_B = 0x58f38ded;
    const uint32_t MIX_L = 0xca01f9dd, MIX_R = 0x4973f715;
    uint32_t hc = INIT_A;
    auto hashmix = [&](uint32_t v) {
        v ^= hc;
        hc *= MULT_A;
        v *= hc;
        v ^= v >> 16;
        return v;
    };
    auto mix = [&](uint32_t x, uint32_t y) {
        uint32_t r = MIX_L * x - MIX_R * y;
        r ^= r >> 16;
        return r;
    };
    uint32_t pool[4];
    for (int i = 0; i < 4; i++) pool[i] = hashmix(i == 0 ? seed : 0);
    for (int a = 0; a < 4; a++)
        for (int b = 0; b < 4; b++)
            if (a != b) pool[b] = mix(pool[b], hashmix(pool[a]));
    uint32_t w[8], hb = INIT_B;
    for (int i = 0; i < 8; i++) {
        uint32_t v = pool[i % 4];
        v ^= hb;
        hb *= MULT_B;
        v *= hb;
        v ^= v >> 16;
        w[i] = v;
    }
    uint64_t v64[4];
    for (int k = 0; k < 4; k++) v64[k] = uint64_t(w[2 * k]) | uint64_t(w[2 * k + 1]) << 32;
    const U128 st{v64[0], v64[1]};
    const uint64_t sq_hi = v64[2], sq_lo = v64[3];
    state_ = U128{};
    inc_ = U128{(sq_hi << 1) | (sq_lo >> 63), (sq_lo << 1) | 1};
    step();
    state_ = add128(state_, st);
    step();
}

void NumpyRandom::step() {
    const U128 M{2549297995355413924ULL, 4865540595714422341ULL};
    state_ = add128(mul128(state_, M), inc_);
}

uint64_t NumpyRandom::next64() {
    step();
    uint64_t x = state_.hi ^ state_.lo;
    unsigned rot = unsigned(state_.hi >> 58);
    return (x >> rot) | (x << ((64 - rot) & 63));
}

double NumpyRandom::next_double() { return double(next64() >> 11) * (1.0 / 9007199254740992.0); }

// ---------------------------------------------------------------- strip model

StripModel StripModel::parse(const std::string& opts) {
    StripModel m;
    size_t i = 0;
    while (i < opts.size()) {
        size_t comma = opts.find(',', i);
        std::string kv = opts.substr(i, comma == std::string::npos ? std::string::npos : comma - i);
        i = comma == std::string::npos ? opts.size() : comma + 1;
        if (kv.empty()) continue;
        size_t eq = kv.find('=');
        if (eq == std::string::npos) throw std::invalid_argument("--sim-strip-opts: expected key=value, got " + kv);
        std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
        auto list = [&]() {
            std::vector<int> out;
            size_t a = 0;
            while (a <= v.size()) {
                size_t c = v.find(':', a);
                out.push_back(std::stoi(v.substr(a, c == std::string::npos ? std::string::npos : c - a)));
                if (c == std::string::npos) break;
                a = c + 1;
            }
            return out;
        };
        if (k == "lead_gate") m.lead_gate = std::stoi(v);
        else if (k == "lead_clear") m.lead_clear = std::stoi(v);
        else if (k == "picture") m.picture = std::stoi(v);
        else if (k == "gap") m.gap = std::stoi(v);
        else if (k == "n_pictures") m.n_pictures = std::stoi(v);
        else if (k == "last_picture") m.last_picture = std::stoi(v);
        else if (k == "trail_clear") m.trail_clear = std::stoi(v);
        else if (k == "overlap12") m.overlap12 = std::stoi(v);
        else if (k == "window_gaps") m.window_gaps = list();
        else if (k == "x_offsets") m.x_offsets = list();
        else if (k == "end_falloff") m.end_falloff = std::stod(v);
        else if (k == "mono") m.mono = v == "1" || v == "true" || v == "True";
        else if (k == "slot_extra") m.slot_extra = std::stoi(v);
        else throw std::invalid_argument("--sim-strip-opts: unknown key " + k);
    }
    return m;
}

std::vector<std::pair<int, int>> StripModel::picture_spans() const {
    int a = lead_gate + lead_clear;
    std::vector<std::pair<int, int>> spans;
    for (int k = 0; k < n_pictures; k++) spans.push_back({a + k * (picture + gap), a + k * (picture + gap) + picture});
    if (last_picture && !spans.empty()) spans.back().second = spans.back().first + last_picture;
    return spans;
}

int StripModel::film_end() const { return picture_spans().back().second + trail_clear; }

int StripModel::window_start(int k, int height) const {
    if (k == 1) return 0;
    int p = height - overlap12;
    for (int j = 3; j <= k; j++) p += height + window_gaps[size_t(std::min(j - 3, int(window_gaps.size()) - 1))];
    return p;
}

int StripModel::x_offset(int k) const { return x_offsets[size_t(std::min(k - 1, int(x_offsets.size()) - 1))]; }

double StripModel::detail(double p, double xu) const {
    if (grid_.empty()) {
        NumpyRandom rng(1234);
        gh_ = film_end() / DETAIL_GRID + 3;
        gw_ = width_units / DETAIL_GRID + 3;
        grid_.resize(size_t(gh_) * gw_);
        for (double& g : grid_) g = rng.uniform(-1, 1);
    }
    double fy = p / DETAIL_GRID;
    double fx = std::clamp(xu / DETAIL_GRID, 0.0, gw_ - 2.001);
    int i = int(fy), j = int(std::floor(fx));
    double ty = fy - i, tx = fx - j;
    auto g = [&](int r, int c) { return grid_[size_t(r) * gw_ + c]; };
    double r0 = g(i, j) * (1 - ty) + g(i + 1, j) * ty, r1 = g(i, j + 1) * (1 - ty) + g(i + 1, j + 1) * ty;
    return r0 * (1 - tx) + r1 * tx;
}

double StripModel::value(double p, double x, int color) const {
    const double PI = 3.141592653589793;
    if (p < lead_gate || p >= film_end()) return 1.0;  // empty gate: lamp straight through
    if (color == 9) return 0.9;
    auto spans = picture_spans();
    if (mono) {
        for (size_t n = 0; n < spans.size(); n++)
            if (spans[n].first <= p && p < spans[n].second) {
                double t = 0.35 + 0.2 * std::sin(2 * PI * (1.3 * x + p / 523.0 + 0.37 * double(n))) +
                           0.1 * std::sin(2 * PI * (3.3 * x - p / 1171.0)) + 0.08 * detail(p, x * width_units);
                return 0.6 * std::clamp(t, 0.03, 1.0);
            }
        double clear = 0.6 * (1.0 - 0.12 * (2 * x - 1) * (2 * x - 1));  // falloff across the film
        double h = std::sin(std::floor(x * width_units) * 12.9898 + std::floor(p / 10) * 78.233) * 43758.5453;
        return (h - std::floor(h)) > 0.97 ? clear * 0.45 : clear;  // dust specks
    }
    double base = color == 1 ? 0.8 : color == 2 ? 0.5 : 0.3;  // orange negative base
    for (size_t n = 0; n < spans.size(); n++)
        if (spans[n].first <= p && p < spans[n].second) {
            double t = 0.55 + 0.2 * std::sin(2 * PI * (1.3 * x + p / 523.0 + 0.37 * double(n))) +
                       0.15 * std::sin(2 * PI * (3.1 * x * (1 + color * 0.1) - p / 1171.0)) +
                       0.08 * std::cos(2 * PI * p / 2389.0) + 0.08 * detail(p, x * width_units);
            return base * std::clamp(t, 0.05, 1.0);
        }
    return base;
}

}  // namespace cs
