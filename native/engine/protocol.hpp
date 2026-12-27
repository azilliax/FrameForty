// SPDX-License-Identifier: GPL-2.0-only
// Nikon Coolscan command layer: a port of coolscan/protocol.py, itself ported from SANE's
// coolscan3 backend (backend/coolscan3.c, (C) 2007-08 Tower Technologies / Alessandro
// Zummo, based on coolscan2.c by Andras Major, Ariel Garcia and Giuseppe Sacco), GPL-2.0.
//
// USB framing: CDB -> write 0xD0, read 1 phase byte (1 status, 2 out, 3 in) -> data ->
// 8 status bytes (sense key [1]&0x0f, ASC [2], ASCQ [3], info [4]).
#pragma once

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "common.hpp"
#include "transport.hpp"

namespace cs {

enum Status : unsigned { READY = 0, BUSY = 1, NO_DOCS = 2, PROCESSING = 4, STATUS_ERROR = 8, REISSUE = 16 };

enum class ScanType : uint8_t { Normal = 0x01, AE = 0x20, AEWB = 0x40 };

constexpr std::array<int, 4> COLOR_CODES{1, 2, 3, 9};  // R, G, B, infrared
constexpr int DEFAULT_READ_BYTES = 256 * 1024;

struct Sense {
    int key = 0, asc = 0, ascq = 0, info = 0;
};

struct CoolscanError : std::runtime_error {
    CoolscanError(const std::string& msg, std::optional<Sense> sense = std::nullopt);
    std::optional<Sense> sense;
};

struct NoFilmError : CoolscanError {
    using CoolscanError::CoolscanError;
};

// For the scanner `model` (info.model: "LS40", "LS50" ...); nullptr if unknown.
const char* adapter_description(const std::string& name, const std::string& model);

struct DeviceInfo {
    std::string vendor, product, revision, model = "unknown";
    int maxbits = 8;
    int resx_optical = 0, resx_max = 0, resx_min = 0;
    int resy_optical = 0, resy_max = 0, resy_min = 0;
    int boundaryx = 0, boundaryy = 0;
    int focus_min = 0, focus_max = 0;
    int n_frames = 1, frame_offset = 0;
    std::string adapter;  // firmware's adapter name (VPD page 0x01), "" if unknown
    Bytes raw_c1;

    std::string adapter_desc() const;
    bool is_strip_adapter() const { return adapter == "6Strip"; }
    int unit_dpi() const { return resx_max; }
    double unit_mm() const { return unit_dpi() ? 25.4 / unit_dpi() : 0.0; }
    std::vector<int> resolutions() const;
};

struct ScanSettings {
    bool preview = false;
    bool negative = false;
    bool infrared = false;
    int samples_per_scan = 1;
    int depth = 8;                      // requested bits; preview forces 8
    std::optional<int> resolution;      // dpi, none = max
    std::optional<int> preview_resolution;  // none = max/10
    int frame = 1;
    double subframe_mm = 0.0;
    std::optional<int> xmin, xmax, ymin, ymax;
    bool autofocus = false;
    std::optional<int> focus;
    bool ae = false, aewb = false;
    double exposure = 1.0;
    std::array<double, 3> exposure_rgb{1200.0, 1200.0, 1000.0};
};

struct Geometry {
    int real_depth = 8, bytes_per_pixel = 1, shift_bits = 0;
    int real_resx = 0, real_resy = 0, pitchx = 1, pitchy = 1;
    int xoffset = 0, yoffset = 0;
    int width = 0, height = 0;             // logical (pixels, lines)
    int real_width = 0, real_height = 0;   // device units
    int odd_padding = 0, n_colors = 3;
    int focusx = 0, focusy = 0;
    std::map<int, uint32_t> exposure;      // colour code -> 10 ns units

    size_t line_bytes_out() const { return size_t(n_colors) * width * bytes_per_pixel; }
    size_t line_bytes_in() const { return line_bytes_out() + size_t(n_colors) * odd_padding; }
};

class Coolscan {
public:
    explicit Coolscan(std::unique_ptr<Transport> t, double ready_timeout_s = 120, double poll_s = 1.0);
    ~Coolscan();

    // identification
    DeviceInfo& inquiry();
    Bytes page_inquiry(int page);
    DeviceInfo& full_inquiry();
    std::string read_adapter();
    std::string query_adapter();  // the adapter's firmware name, without logging (throws CoolscanError)
    void mode_select();
    void reserve_unit();
    void release_unit();
    DeviceInfo& open();
    void close();
    std::string no_film_message() const;
    bool film_present();

    // mechanics
    void execute();
    void load();
    void eject();
    void reset();
    void set_focus(int focus);
    int read_focus();
    int autofocus(int x, int y);

    // scanning
    Geometry geometry(const ScanSettings& s) const;
    std::array<double, 3> autoexposure(const ScanSettings& s, bool wb);
    Geometry start(ScanSettings& s);
    int lines_per_read(const Geometry& g, const ScanSettings& s) const;
    Bytes read_lines(const Geometry& g, const ScanSettings& s, int count);
    int lines_read() const { return lines_read_; }
    void finish() { scanning_ = false; }
    void cancel();

    // low level
    Bytes issue(const Bytes& cdb, const Bytes& data_out = {}, size_t n_in = 0, bool check = true);
    unsigned scanner_ready(unsigned flags = READY);

    DeviceInfo info;
    unsigned status = READY;
    Sense sense;
    int focus = 0;
    int read_chunk_bytes = DEFAULT_READ_BYTES;  // <= 0: one line per READ
    double ready_timeout_s, poll_s;

private:
    int phase_check();
    Bytes read_image_data(size_t n);
    bool parse_sense(int key, int asc, int ascq, int info);
    void vendor_e0(int sub);
    void set_boundary(const ScanSettings& s);
    void send_lut(const Geometry& g, const ScanSettings& s);
    void set_window(const Geometry& g, const ScanSettings& s, ScanType kind);
    std::map<int, uint32_t> get_exposure(const Geometry& g);
    void scan(Geometry& g, const ScanSettings& s, ScanType kind);

    std::unique_ptr<Transport> t_;
    bool scanning_ = false, reserved_ = false, closed_ = false;
    int lines_read_ = 0;
};

}  // namespace cs
