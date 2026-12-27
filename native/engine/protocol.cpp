// SPDX-License-Identifier: GPL-2.0-only
// Port of coolscan/protocol.py (from SANE coolscan3.c, GPL-2.0). See protocol.hpp.
#include "protocol.hpp"

#include <algorithm>
#include <cmath>

namespace cs {

namespace {

// The CDB length of each command used; issue() refuses any other length or opcode.
int cdb_len(int op) {
    switch (op) {
        case 0x00: case 0x12: case 0x15: case 0x16: case 0x17: case 0x1A: case 0x1B:
        case 0x1C: case 0x1D: case 0xC0: case 0xC1: return 6;
        case 0x24: case 0x25: case 0x28: case 0x2A: case 0xE0: case 0xE1: return 10;
        default: return 0;
    }
}

// INQUIRY's product string -> the model name SANE's coolscan3 uses for it.
const char* model_for(const std::string& product) {
    static const std::pair<const char*, const char*> m[] = {
        {"COOLSCANIII", "LS30"}, {"LS-40 ED", "LS40"},   {"LS-50 ED", "LS50"},   {"LS-2000", "LS2000"},
        {"LS-4000 ED", "LS4000"}, {"LS-5000 ED", "LS5000"}, {"LS-8000 ED", "LS8000"}};
    for (auto& [p, model] : m)
        if (product == p) return model;
    return "unknown";
}

const char* sense_text(int key, int asc) {
    if (key == 0x02 && asc == 0x04) return "not ready / processing";
    if (key == 0x02 && asc == 0x3A) return "no film / no adapter loaded";
    if (key == 0x05 && asc == 0x20) return "invalid command opcode";
    if (key == 0x05 && asc == 0x24) return "invalid field in CDB";
    if (key == 0x05 && asc == 0x26) return "invalid field in parameter list";
    if (key == 0x06 && asc == 0x29) return "power on / reset occurred";
    if (key == 0x06 && asc == 0x2A) return "parameters changed";
    return "";
}

std::string trim(const uint8_t* p, size_t n) {
    std::string s(reinterpret_cast<const char*>(p), n);
    size_t a = s.find_first_not_of(" \t\r\n\0", 0, 5), b = s.find_last_not_of(" \t\r\n\0", std::string::npos, 5);
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::string with_sense(const std::string& msg, const std::optional<Sense>& s) {
    if (!s) return msg;
    const char* d = sense_text(s->key, s->asc);
    return msg + strf(" [sense %02x-%02x-%02x-%02x%s%s]", s->key, s->asc, s->ascq, s->info, *d ? " " : "", d);
}

}  // namespace

CoolscanError::CoolscanError(const std::string& msg, std::optional<Sense> s)
    : std::runtime_error(with_sense(msg, s)), sense(s) {}

const char* adapter_description(const std::string& name, const std::string& model) {
    // Names from INQUIRY VPD page 0x01. Verified on a real LS-40 (2026-12-11): "Mount"
    // (MA-20) and "6Strip" (SA-21). The others come from the Nikon-Coolscan-RE notes, which
    // find the same names in the LS-50's firmware. Its slide mount adapter is the MA-21.
    if (name == "Mount" && model != "LS40" && model != "LS4000") return "MA-21 slide mount adapter";
    static const std::pair<const char*, const char*> a[] = {
        {"Mount", "MA-20 slide mount adapter"},  {"6Strip", "SA-21 strip film adapter"},
        {"Strip", "strip film adapter (untested)"}, {"240", "IA-20 APS adapter (untested)"},
        {"Feeder", "slide feeder (untested)"},   {"36Strip", "roll film adapter (untested)"},
        {"Test", "factory test adapter"}};
    for (auto& [n, d] : a)
        if (name == n) return d;
    return nullptr;
}

std::string DeviceInfo::adapter_desc() const {
    if (adapter.empty()) return "none or unknown";
    const char* d = adapter_description(adapter, model);
    return d ? d : "unknown adapter '" + adapter + "'";
}

std::vector<int> DeviceInfo::resolutions() const {
    std::vector<int> r;
    if (!resx_min) return r;
    int n = resx_max / resx_min;
    for (int p = 1; p <= n; p++) r.push_back(resx_max / p);
    return r;
}

Coolscan::Coolscan(std::unique_ptr<Transport> t, double ready_timeout_s, double poll_s)
    : ready_timeout_s(ready_timeout_s), poll_s(poll_s), t_(std::move(t)) {}

Coolscan::~Coolscan() { close(); }

// ---------------------------------------------------------------- low level

int Coolscan::phase_check() {
    t_->write({0xD0});
    Bytes r = t_->read(1);
    if (r.size() != 1) throw CoolscanError(strf("phase check returned %zu bytes", r.size()));
    return r[0];
}

Bytes Coolscan::read_image_data(size_t n) {
    // The firmware sends image data in DMA bursts of up to 4094 bytes (not whole 64-byte
    // packets), so one USB read may end early. Only image READs loop: for other commands
    // a short reply is legitimate and a second read would wait for the timeout.
    Bytes buf;
    buf.reserve(n);
    while (buf.size() < n) {
        Bytes part;
        try {
            part = t_->read(n - buf.size());
        } catch (const TransportError& e) {
            if (buf.empty()) throw;
            throw CoolscanError(strf("image READ stopped after %zu of %zu bytes: %s", buf.size(), n, e.what()));
        }
        if (part.empty()) break;
        buf.insert(buf.end(), part.begin(), part.end());
    }
    return buf;
}

bool Coolscan::parse_sense(int key, int asc, int ascq, int info) {
    sense = {key, asc, ascq, info};
    uint32_t code = uint32_t(key) << 24 | uint32_t(asc) << 16 | uint32_t(ascq) << 8 | uint32_t(info);
    bool ok = true;
    if (key == 0x00) {
        status = READY;
    } else if (key == 0x02) {
        if (asc == 0x04) status = PROCESSING;
        else if (asc == 0x3A) status = NO_DOCS;
        else { status = STATUS_ERROR; ok = false; }
    } else if (key == 0x09) {
        // Vendor sense 09-80-06-00/01: the command is to be sent again (SANE's REISSUE).
        if (code == 0x09800600 || code == 0x09800601) status = REISSUE;
    } else {
        status = STATUS_ERROR;
        ok = false;
    }
    if (key) logf(Level::Debug, "sense %02x-%02x-%02x-%02x -> status %u", key, asc, ascq, info, status);
    return ok;
}

Bytes Coolscan::issue(const Bytes& cdb, const Bytes& data_out, size_t n_in, bool check) {
    int op = cdb.empty() ? -1 : cdb[0];
    if (op < 0 || cdb_len(op) != int(cdb.size()))
        throw std::invalid_argument(strf("bad CDB for opcode 0x%02x: %s", op, hex(cdb).c_str()));
    if (!data_out.empty() && n_in) throw std::invalid_argument("both data in and data out requested");
    if (log_enabled(Level::Debug))
        logf(Level::Debug, "CMD %s%s%s", hex(cdb).c_str(),
             data_out.empty() ? "" : strf(" +%zu out", data_out.size()).c_str(),
             n_in ? strf(" <-%zu in", n_in).c_str() : "");

    status = READY;
    t_->write(cdb);
    int phase = phase_check();
    Bytes data_in;
    bool status_only = false;
    size_t n_data = data_out.empty() ? n_in : data_out.size();
    if (phase == 2) {
        if (data_out.empty()) throw CoolscanError(strf("unexpected data-out phase for opcode 0x%02x", op));
        t_->write(data_out);
    } else if (phase == 3) {
        if (!n_in) throw CoolscanError(strf("unexpected data-in phase for opcode 0x%02x", op));
        // READ with data type 0 is image data, which may come in several transfers.
        data_in = (op == 0x28 && cdb[2] == 0x00) ? read_image_data(n_in) : t_->read(n_in);
        if (data_in.size() != n_in)
            logf(Level::Warning, "short data-in for 0x%02x: %zu of %zu bytes", op, data_in.size(), n_in);
    } else if (phase == 0) {
        throw CoolscanError(strf("scanner did not accept command 0x%02x (phase 0)", op));
    } else if (n_data) {
        // Status phase straight away although data was expected: counted as a failure
        // whatever the status bytes say.
        logf(Level::Debug, "non-data phase %d but %zu data bytes expected", phase, n_data);
        status_only = true;
    }
    Bytes st = t_->read(8);
    if (st.size() != 8) throw CoolscanError(strf("expected 8 status bytes, got %zu", st.size()));
    bool ok = parse_sense(st[1] & 0x0F, st[2], st[3], st[4]);
    if (check && (!ok || status_only)) throw CoolscanError(strf("command 0x%02x failed", op), sense);
    return data_in;
}

unsigned Coolscan::scanner_ready(unsigned flags) {
    // TEST UNIT READY until every status bit not in `flags` is clear. Returns every
    // status seen while waiting, so callers notice a transient "no film".
    unsigned seen = READY;
    int retry = 3;
    double start = now_s();
    for (bool first = true;; first = false) {
        if (!first) sleep_s(poll_s);
        try {
            issue(Bytes(6, 0));
        } catch (const CoolscanError&) {
            if (--retry < 0) throw;
        }
        seen |= status;
        if (!(status & ~flags)) return seen;
        if (now_s() - start > ready_timeout_s)
            throw CoolscanError("timed out waiting for scanner to become ready", sense);
    }
}

// ---------------------------------------------------------------- identification

DeviceInfo& Coolscan::inquiry() {
    scanner_ready(NO_DOCS);
    Bytes r = issue(from_hex("12 00 00 00 24 00"), {}, 36);
    if (r.size() < 36) throw CoolscanError("short INQUIRY reply");
    info.vendor = trim(&r[8], 8);
    info.product = trim(&r[16], 16);
    info.revision = trim(&r[32], 4);
    info.model = model_for(info.product);
    logf(Level::Info, "Scanner: %s %s rev %s (%s)", info.vendor.c_str(), info.product.c_str(),
         info.revision.c_str(), info.model.c_str());
    return info;
}

Bytes Coolscan::page_inquiry(int page) {
    // Twice: first the 4-byte header for the page's length (byte 3), then the whole page.
    scanner_ready(NO_DOCS);
    Bytes r = issue({0x12, 0x01, uint8_t(page), 0x00, 0x04, 0x00}, {}, 4);
    if (r.size() < 4) throw CoolscanError("short page inquiry reply");
    int n = r[3] + 4;
    scanner_ready(NO_DOCS);
    return issue({0x12, 0x01, uint8_t(page), 0x00, uint8_t(n), 0x00}, {}, size_t(n));
}

DeviceInfo& Coolscan::full_inquiry() {
    Bytes r = page_inquiry(0xC1);
    if (r.size() < 83) throw CoolscanError("short inquiry page C1");
    DeviceInfo& i = info;
    i.raw_c1 = r;
    i.maxbits = r[82];
    if (i.model == "LS30") i.maxbits = 10;
    auto w = [&](int o) { return int(get16(&r[o])); };
    auto l = [&](int o) { return int(get32(&r[o])); };
    i.resx_optical = w(18); i.resx_max = w(20); i.resx_min = w(22);
    i.boundaryx = l(36);
    i.resy_optical = w(40); i.resy_max = w(42); i.resy_min = w(44);
    i.boundaryy = l(58);
    i.focus_min = w(76); i.focus_max = w(78);
    i.n_frames = r[75];
    i.frame_offset = int(i.resy_max * 1.5 + 1);  // SANE: "works for LS-30, maybe not for others"
    return i;
}

std::string Coolscan::query_adapter() {
    // Page layout on a real LS-40 (2026-12-11): 06 01 00 <n> <len> <name> 00.
    Bytes r = page_inquiry(0x01);
    std::string name;
    if (r.size() > 5) {
        size_t len = std::min<size_t>(r[4], r.size() - 5);
        name.assign(reinterpret_cast<const char*>(&r[5]), len);
        name = name.substr(0, name.find('\0'));
        name = trim(reinterpret_cast<const uint8_t*>(name.data()), name.size());
    }
    return name;
}

std::string Coolscan::read_adapter() {
    std::string name;
    try {
        name = query_adapter();
    } catch (const CoolscanError& e) {
        logf(Level::Info, "adapter: page 0x01 unreadable (%s)", e.what());
        info.adapter.clear();
        return "";
    }
    info.adapter = name;
    logf(Level::Info, "Adapter: %s ('%s')", info.adapter_desc().c_str(), name.c_str());
    if (info.is_strip_adapter() && info.boundaryy) {
        // Real LS-40 + SA-21 (2026-12-11): the firmware captures in slots of boundaryy
        // (4332) units; SANE's 4351 lets later windows drift out of their slot.
        info.frame_offset = info.boundaryy;
    }
    return name;
}

void Coolscan::mode_select() {
    // The parameter list carries the base resolution as the device unit: every position
    // and size sent later is in units of 1/unit_dpi inch.
    scanner_ready(NO_DOCS);
    Bytes d = from_hex("00 00 00 08 00 00 00 00 00 00 00 01 03 06 00 00");
    put16(d, uint32_t(info.unit_dpi()));
    d.push_back(0); d.push_back(0);
    issue(from_hex("15 10 00 00 14 00"), d);
}

void Coolscan::reserve_unit() { issue(from_hex("16 00 00 00 00 00")); reserved_ = true; }
void Coolscan::release_unit() { issue(from_hex("17 00 00 00 00 00")); reserved_ = false; }

DeviceInfo& Coolscan::open() {
    inquiry();
    if (info.model == "unknown") throw CoolscanError("unsupported scanner product string '" + info.product + "'");
    full_inquiry();
    read_adapter();
    mode_select();
    reserve_unit();
    return info;
}

void Coolscan::close() {
    if (closed_ || !t_) return;
    closed_ = true;
    try {
        if (scanning_) cancel();
        if (reserved_) release_unit();
    } catch (const std::exception& e) {
        logf(Level::Warning, "error while releasing scanner: %s", e.what());
    }
    t_->close();
}

std::string Coolscan::no_film_message() const {
    if (info.is_strip_adapter())
        // Real SA-21 (2026-12-11): it ejected a loaded strip by itself after <= ~11 min idle.
        return "no film in the SA-21 strip adapter. It ejects the strip by itself after some minutes idle: "
               "push the strip back in and wait for the light to stop blinking";
    return "no film or adapter in the scanner";
}

bool Coolscan::film_present() {
    scanner_ready(NO_DOCS);
    return !(status & NO_DOCS);
}

// ---------------------------------------------------------------- mechanics

void Coolscan::execute() {
    scanner_ready(NO_DOCS);
    issue(from_hex("c1 00 00 00 00 00"));
}

// Vendor command E0 with a sub-command (load, eject, reset ...), then EXECUTE to run it.
void Coolscan::vendor_e0(int sub) {
    scanner_ready(NO_DOCS);
    issue({0xE0, 0x00, uint8_t(sub), 0, 0, 0, 0, 0, 0x0D, 0x00}, Bytes(13, 0));
    execute();
}

void Coolscan::load() { vendor_e0(0xD1); scanner_ready(); }
// Once the film is out the scanner reports "no film" (02-3A-00-01 on a real SA-21).
void Coolscan::eject() { vendor_e0(0xD0); scanner_ready(NO_DOCS); }
void Coolscan::reset() { vendor_e0(0x80); scanner_ready(NO_DOCS); }

void Coolscan::set_focus(int f) {
    scanner_ready(READY);
    Bytes d{0x00};
    put32(d, uint32_t(f));
    d.resize(9, 0);
    issue(from_hex("e0 00 c1 00 00 00 00 00 09 00"), d);
    execute();
    focus = f;
}

int Coolscan::read_focus() {
    scanner_ready(READY);
    Bytes r = issue(from_hex("e1 00 c1 00 00 00 00 00 0d 00"), {}, 13);
    if (r.size() < 5) throw CoolscanError("short focus reply");
    focus = int(get32(&r[1]));
    logf(Level::Debug, "focus position: %d", focus);
    return focus;
}

int Coolscan::autofocus(int x, int y) {
    read_focus();
    scanner_ready(READY);
    Bytes d{0x00};
    put32(d, uint32_t(x));
    put32(d, uint32_t(y));
    issue(from_hex("e0 00 a0 00 00 00 00 00 09 00"), d);
    execute();
    return read_focus();
}

// ---------------------------------------------------------------- geometry

// Geometry and boundaries are worked out from the resolutions and device unit the scanner
// reports: without them (before full_inquiry) every division by them would be by zero.
static void need_inquiry(const DeviceInfo& i) {
    if (i.resx_max <= 0 || i.resy_max <= 0)
        throw CoolscanError("the scanner's details haven't been read yet (full_inquiry)");
}

Geometry Coolscan::geometry(const ScanSettings& s) const {
    const DeviceInfo& i = info;
    need_inquiry(i);
    Geometry g;
    g.real_depth = s.preview ? 8 : s.depth;
    if (g.real_depth > i.maxbits)
        throw std::invalid_argument(strf("depth %d exceeds scanner maximum %d", g.real_depth, i.maxbits));
    g.bytes_per_pixel = g.real_depth > 8 ? 2 : 1;
    g.shift_bits = 8 * g.bytes_per_pixel - g.real_depth;
    int resx, resy;
    if (s.preview) {
        resx = resy = s.preview_resolution.value_or(std::max(i.resx_max / 10, i.resx_min));
    } else {
        resx = resy = s.resolution.value_or(i.resx_max);
    }
    g.pitchx = std::max(1, i.resx_max / resx);
    g.pitchy = std::max(1, i.resy_max / resy);
    g.real_resx = i.resx_max / g.pitchx;
    g.real_resy = i.resy_max / g.pitchy;
    int xmin = s.xmin.value_or(0), xmax = s.xmax.value_or(i.boundaryx - 1);
    int ymin = s.ymin.value_or(0), ymax = s.ymax.value_or(i.boundaryy - 1);
    if (xmin > xmax) std::swap(xmin, xmax);
    if (ymin > ymax) std::swap(ymin, ymax);
    int sub = s.subframe_mm != 0.0 ? int(s.subframe_mm / i.unit_mm()) : 0;
    g.xoffset = xmin;
    g.yoffset = ymin + (s.frame - 1) * i.frame_offset + sub;
    g.width = (xmax - xmin + 1) / g.pitchx;
    g.height = (ymax - ymin + 1) / g.pitchy;
    g.real_width = g.width * g.pitchx;
    g.real_height = g.height * g.pitchy;
    // As in SANE: 8-bit lines of odd width come with a pad byte per colour (not on the
    // LS-30 and LS-2000).
    g.odd_padding = (g.bytes_per_pixel == 1 && (g.width & 1) && i.model != "LS30" && i.model != "LS2000") ? 1 : 0;
    g.n_colors = (s.infrared && !s.preview) ? 4 : 3;
    // exposure_rgb is in microseconds; the scanner takes units of 10 ns.
    for (int k = 0; k < 3; k++)
        g.exposure[COLOR_CODES[k]] = uint32_t(std::max(1, int(s.exposure * s.exposure_rgb[k] * 100.0)));
    g.focusx = g.xoffset + g.real_width / 2;
    g.focusy = g.yoffset + g.real_height / 2;
    return g;
}

// ---------------------------------------------------------------- scan setup

// SEND, data type 0x88: where each of the adapter's frames lies (start, left, end, right,
// in device units).
void Coolscan::set_boundary(const ScanSettings& s) {
    const DeviceInfo& i = info;
    need_inquiry(i);
    scanner_ready(READY);
    uint32_t n = 4 + uint32_t(i.n_frames) * 16;
    Bytes cdb = from_hex("2a 00 88 00 00 03");
    put24(cdb, n);
    cdb.push_back(0);
    int sub = s.subframe_mm != 0.0 ? int(s.subframe_mm / i.unit_mm()) : 0;
    Bytes d;
    put16(d, n);
    d.push_back(uint8_t(i.n_frames));
    d.push_back(uint8_t(i.n_frames));
    for (int k = 0; k < i.n_frames; k++) {
        // A negative start is rejected by the real LS-40 (05-26-00, 2026-12-10): clamp.
        int start = std::max(0, i.frame_offset * k + sub);
        put32(d, uint32_t(start));
        put32(d, 0);
        put32(d, uint32_t(start + i.frame_offset - 1));
        put32(d, uint32_t(i.boundaryx - 1));
    }
    issue(cdb, d);
}

// SEND, data type 0x03: an identity lookup table per colour, so the raw values come through
// unchanged.
void Coolscan::send_lut(const Geometry& g, const ScanSettings&) {
    uint32_t n_lut = 1u << info.maxbits;
    for (int c = 0; c < g.n_colors; c++) {
        Bytes d;
        d.reserve(2 * n_lut);
        for (uint32_t v = 0; v < n_lut; v++) put16(d, v);
        Bytes cdb = from_hex("2a 00 03 00");
        cdb.push_back(uint8_t(COLOR_CODES[c]));
        cdb.push_back(0x01);
        put24(cdb, 2 * n_lut);
        cdb.push_back(0);
        issue(cdb, d);
    }
}

void Coolscan::set_window(const Geometry& g, const ScanSettings& s, ScanType kind) {
    // One window per colour. CDB byte 9 is 0x80 for these four models, as in SANE.
    const std::string& m = info.model;
    Bytes cdb = from_hex((m == "LS40" || m == "LS4000" || m == "LS50" || m == "LS5000")
                             ? "24 00 00 00 00 00 00 00 3a 80" : "24 00 00 00 00 00 00 00 3a 00");
    for (int c = 0; c < g.n_colors; c++) {
        scanner_ready(READY);
        int code = COLOR_CODES[c];
        Bytes d = from_hex("00 00 00 00 00 00 00 32");
        d.push_back(uint8_t(code));
        d.push_back(0);
        put16(d, uint32_t(g.real_resx));
        put16(d, uint32_t(g.real_resy));
        put32(d, uint32_t(g.xoffset));
        put32(d, uint32_t(g.yoffset));
        put32(d, uint32_t(g.real_width));
        put32(d, uint32_t(g.real_height));
        for (int v : {0x00, 0x00, 0x00, 0x05, g.real_depth}) d.push_back(uint8_t(v));
        d.resize(d.size() + 13, 0);
        d.push_back(uint8_t(((s.samples_per_scan - 1) << 4) & 0xFF));
        d.push_back(uint8_t(0x80 | (s.negative ? 0 : 1)));
        d.push_back(uint8_t(kind));
        d.push_back(s.samples_per_scan == 1 ? 0x02 : 0x10);
        d.push_back(0x02);
        d.push_back(0xFF);
        if (c == 3) {
            d.resize(d.size() + 4, 0);
        } else {
            put32(d, g.exposure.at(code));
        }
        if (d.size() != 0x3A) throw std::logic_error("set window descriptor has the wrong size");
        issue(cdb, d);
    }
}

std::map<int, uint32_t> Coolscan::get_exposure(const Geometry&) {
    // Only R, G, B: the LS-40 rejects GET WINDOW for the infrared channel (05-24).
    scanner_ready(NO_DOCS);
    std::map<int, uint32_t> out;
    for (int k = 0; k < 3; k++) {
        int code = COLOR_CODES[k];
        Bytes cdb = from_hex("25 01 00 00 00");
        cdb.push_back(uint8_t(code));
        for (int v : {0x00, 0x00, 0x3a, 0x00}) cdb.push_back(uint8_t(v));
        Bytes r = issue(cdb, {}, 58);
        if (r.size() < 58) throw CoolscanError("short GET WINDOW reply");
        out[code] = get32(&r[54]);
        logf(Level::Debug, "exposure colour %d: %u x 10ns", code, out[code]);
    }
    return out;
}

void Coolscan::scan(Geometry& g, const ScanSettings& s, ScanType kind) {
    scanner_ready(NO_DOCS);
    if (status & NO_DOCS) throw NoFilmError(no_film_message(), sense);
    set_boundary(s);
    try {
        set_focus(focus);
    } catch (const CoolscanError& e) {  // SANE ignores errors here too
        logf(Level::Debug, "set_focus: %s", e.what());
    }
    scanner_ready(READY);
    if (kind == ScanType::Normal) {
        try {
            send_lut(g, s);
        } catch (const CoolscanError& e) {
            logf(Level::Debug, "send_lut: %s", e.what());
        }
    }
    set_window(g, s, kind);
    try {
        for (auto& [code, v] : get_exposure(g)) g.exposure[code] = v;
    } catch (const CoolscanError& e) {  // informational only
        logf(Level::Warning, "could not read back exposure: %s", e.what());
    }
    // SCAN, with the colour codes to capture as its data.
    Bytes cdb = from_hex(g.n_colors == 3 ? "1b 00 00 00 03 00" : "1b 00 00 00 04 00");
    Bytes d = from_hex(g.n_colors == 3 ? "01 02 03" : "01 02 03 09");
    issue(cdb, d);
    if (status == REISSUE) issue(cdb, d);
}

std::array<double, 3> Coolscan::autoexposure(const ScanSettings& s, bool wb) {
    Geometry g = geometry(s);
    scan(g, s, wb ? ScanType::AEWB : ScanType::AE);
    auto e = get_exposure(g);
    std::array<double, 3> rgb{e[1] / 100.0, e[2] / 100.0, e[3] / 100.0};
    logf(Level::Info, "auto-exposure result (R,G,B): %.1f %.1f %.1f", rgb[0], rgb[1], rgb[2]);
    return rgb;
}

// ---------------------------------------------------------------- scanning

Geometry Coolscan::start(ScanSettings& s) {
    scanner_ready(NO_DOCS);
    if (status & NO_DOCS) throw NoFilmError(no_film_message(), sense);
    if (s.autofocus) {
        Geometry g0 = geometry(s);
        autofocus(g0.focusx, g0.focusy);
    } else if (s.focus) {
        focus = *s.focus;
    } else {
        // Keep the lens where it is: SANE's default focus 0 is badly out of focus on the
        // LS-40 (autofocus finds ~160).
        read_focus();
    }
    if (s.aewb || s.ae) {
        s.exposure = 1.0;
        s.exposure_rgb = autoexposure(s, s.aewb);
    }
    Geometry g = geometry(s);
    scanning_ = true;
    lines_read_ = 0;
    scan(g, s, ScanType::Normal);
    return g;
}

int Coolscan::lines_per_read(const Geometry& g, const ScanSettings& s) const {
    long n = long(g.line_bytes_in()) * s.samples_per_scan;
    if (read_chunk_bytes <= 0) return 1;
    // READ's transfer length has 24 bits.
    return int(std::max(1L, std::min(read_chunk_bytes / n, 0xFFFFFFL / n)));
}

Bytes Coolscan::read_lines(const Geometry& g, const ScanSettings& s, int count) {
    // Never asks past the last line: asking for more than is left ends in a short
    // transfer with sense 0B-4B-00 (Nikon-Coolscan-RE, scan-data-transfer.md).
    size_t n = g.line_bytes_in() * size_t(s.samples_per_scan);
    count = std::min(count, g.height - lines_read_);
    if (count <= 0) throw CoolscanError(strf("all %d lines have already been read", g.height));
    unsigned seen = scanner_ready(READY);
    if (lines_read_ == 0 && (seen & NO_DOCS)) {
        // LS-40 + SA-21 past the end of the strip: after SCAN 02-04-01, 06-3F-03, then
        // 02-3A-00-04 once, then ready; the first READ fails with 05-2C-00.
        scanning_ = false;
        throw NoFilmError(strf("no film at frame %d (past the end of the strip?)", s.frame), sense);
    }
    size_t want = n * size_t(count);
    Bytes cdb = from_hex("28 00 00 00 00 00");
    put24(cdb, uint32_t(want));
    cdb.push_back(0);
    Bytes r = issue(cdb, {}, want);
    if (r.size() != want)
        throw CoolscanError(strf("READ of %d line(s) returned %zu of %zu bytes", count, r.size(), want), sense);
    lines_read_ += count;
    return r;
}

void Coolscan::cancel() {
    try {
        issue(from_hex("c0 00 00 00 00 00"), {}, 0, false);
    } catch (...) {
        scanning_ = false;
        throw;
    }
    scanning_ = false;
}

}  // namespace cs
