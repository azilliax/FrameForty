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

// What the last TEST UNIT READY (or other command) reported, from its sense data
// (parse_sense). Bit flags, so scanner_ready can collect every status seen.
enum Status : unsigned { READY = 0, BUSY = 1, NO_DOCS = 2, PROCESSING = 4, STATUS_ERROR = 8, REISSUE = 16 };

// SET WINDOW's scan kind: an image, or the scanner's own auto-exposure pass (AEWB: with
// white balance).
enum class ScanType : uint8_t { Normal = 0x01, AE = 0x20, AEWB = 0x40 };

constexpr std::array<int, 4> COLOR_CODES{1, 2, 3, 9};  // R, G, B, infrared
constexpr int DEFAULT_READ_BYTES = 256 * 1024;  // image data asked for per READ (whole lines)

// Sense data from a command's 8 status bytes (see the framing above).
struct Sense {
    int key = 0, asc = 0, ascq = 0, info = 0;
};

// A command failed or the scanner answered out of protocol. `sense` when the scanner gave
// one; the message then ends with it, decoded where it's known.
struct CoolscanError : std::runtime_error {
    CoolscanError(const std::string& msg, std::optional<Sense> sense = std::nullopt);
    std::optional<Sense> sense;
};

// No film or adapter in the scanner, or no film at the strip window asked for.
struct NoFilmError : CoolscanError {
    using CoolscanError::CoolscanError;
};

// A description of the adapter whose firmware name (VPD page 0x01) is `name`, e.g. "Mount".
// For the scanner `model` (info.model: "LS40", "LS50" ...); nullptr if unknown.
const char* adapter_description(const std::string& name, const std::string& model);

// What the scanner reports about itself: INQUIRY (vendor, product, revision), VPD page
// 0xC1 (resolutions, scan area, focus range, bit depth, frames) and page 0x01 (adapter).
// Positions and sizes are in device units of 1/unit_dpi() inch (set by mode_select).
struct DeviceInfo {
    std::string vendor, product, revision, model = "unknown";  // model: SANE's name, "LS40" ...
    int maxbits = 8;                    // most bits per sample it scans
    int resx_optical = 0, resx_max = 0, resx_min = 0;  // dpi
    int resy_optical = 0, resy_max = 0, resy_min = 0;
    int boundaryx = 0, boundaryy = 0;   // scan area of one frame (device units)
    int focus_min = 0, focus_max = 0;
    int n_frames = 1, frame_offset = 0; // frames the adapter holds; device units from one to the next
    std::string adapter;  // firmware's adapter name (VPD page 0x01), "" if unknown
    Bytes raw_c1;         // page 0xC1 as read

    std::string adapter_desc() const;  // for people; "none or unknown" when there's no name
    bool is_strip_adapter() const { return adapter == "6Strip"; }
    int unit_dpi() const { return resx_max; }
    double unit_mm() const { return unit_dpi() ? 25.4 / unit_dpi() : 0.0; }
    // resx_max divided by 1, 2, 3 ... down to resx_min (2900, 1450, 966 ... on the LS-40):
    // the resolutions geometry() scans at, as it steps in whole device units.
    std::vector<int> resolutions() const;
};

// One scan as asked for. Positions are device units (see DeviceInfo).
struct ScanSettings {
    bool preview = false;               // quick 8-bit scan at preview_resolution, no infrared
    bool negative = false;
    bool infrared = false;
    int samples_per_scan = 1;           // multi-sampling: each line is read this many times
    int depth = 8;                      // requested bits; preview forces 8
    std::optional<int> resolution;      // dpi, none = max
    std::optional<int> preview_resolution;  // none = max/10
    int frame = 1;                      // window in the adapter, from 1
    double subframe_mm = 0.0;           // shifts every window along the film
    std::optional<int> xmin, xmax, ymin, ymax;  // within the frame; none = its edge
    bool autofocus = false;
    std::optional<int> focus;           // lens position; none (and no autofocus): leave the lens where it is
    bool ae = false, aewb = false;      // the scanner's own auto-exposure (aewb: with white balance)
    double exposure = 1.0;              // factor on exposure_rgb
    std::array<double, 3> exposure_rgb{1200.0, 1200.0, 1000.0};  // R, G, B in microseconds
};

// A scan's window and data layout, worked out from DeviceInfo and ScanSettings (no I/O).
struct Geometry {
    int real_depth = 8, bytes_per_pixel = 1, shift_bits = 0;  // shift_bits: unused low bits per sample
    int real_resx = 0, real_resy = 0, pitchx = 1, pitchy = 1;  // pitch: device units per pixel
    int xoffset = 0, yoffset = 0;          // window start (device units; yoffset includes the frame)
    int width = 0, height = 0;             // logical (pixels, lines)
    int real_width = 0, real_height = 0;   // device units
    int odd_padding = 0, n_colors = 3;     // odd_padding: pad bytes per colour per line (8-bit, odd width)
    int focusx = 0, focusy = 0;            // autofocus point: the window's centre
    std::map<int, uint32_t> exposure;      // colour code -> 10 ns units

    size_t line_bytes_out() const { return size_t(n_colors) * width * bytes_per_pixel; }
    // One line (one sample) as the scanner sends it, padding included.
    size_t line_bytes_in() const { return line_bytes_out() + size_t(n_colors) * odd_padding; }
};

// One scanner, over a Transport (USB or the simulator). Blocking and not thread-safe: use
// it from one thread at a time. Commands throw CoolscanError (and the transport's
// TransportError). A scan: start(), read_lines() until lines_read() reaches the height,
// then finish(); or cancel() part way.
class Coolscan {
public:
    // ready_timeout_s: how long scanner_ready waits; poll_s: between its polls.
    explicit Coolscan(std::unique_ptr<Transport> t, double ready_timeout_s = 120, double poll_s = 1.0);
    ~Coolscan();

    // identification
    DeviceInfo& inquiry();         // INQUIRY: vendor, product, revision, model
    Bytes page_inquiry(int page);  // one VPD page, whole
    DeviceInfo& full_inquiry();    // page 0xC1 into info
    std::string read_adapter();    // page 0x01 into info.adapter and logged; "" if unreadable
    std::string query_adapter();  // the adapter's firmware name, without logging (throws CoolscanError)
    void mode_select();            // device units of 1/resx_max inch
    void reserve_unit();
    void release_unit();
    // INQUIRY, page 0xC1, the adapter, MODE SELECT and RESERVE UNIT: ready for any job.
    // Throws CoolscanError for a scanner coolscan3 doesn't know.
    DeviceInfo& open();
    // Cancels a scan in progress, releases the reservation (errors only logged) and closes
    // the transport. Once; the destructor calls it too.
    void close();
    std::string no_film_message() const;
    bool film_present();           // waits until ready apart from "no film"

    // mechanics
    void execute();                // runs the vendor command just sent (C1)
    void load();
    void eject();
    void reset();
    void set_focus(int focus);
    int read_focus();
    int autofocus(int x, int y);   // at (x, y) in device units; returns the focus found

    // scanning
    Geometry geometry(const ScanSettings& s) const;
    // The scanner's own auto-exposure pass; returns R, G, B in microseconds.
    std::array<double, 3> autoexposure(const ScanSettings& s, bool wb);
    // Focus, auto-exposure if asked (written back into `s`), then the scan is started.
    // Throws NoFilmError if the scanner is empty.
    Geometry start(ScanSettings& s);
    int lines_per_read(const Geometry& g, const ScanSettings& s) const;  // for read_chunk_bytes
    // The next `count` lines (fewer at the end), raw: line_bytes_in() per sample.
    Bytes read_lines(const Geometry& g, const ScanSettings& s, int count);
    int lines_read() const { return lines_read_; }
    void finish() { scanning_ = false; }  // after the last line: nothing left to cancel
    void cancel();                        // CANCEL: stops a scan part way

    // low level
    // One command through the USB framing: CDB, phase, data out or `n_in` bytes in, status.
    // Returns the data in. `check`: throw CoolscanError when the status is an error.
    Bytes issue(const Bytes& cdb, const Bytes& data_out = {}, size_t n_in = 0, bool check = true);
    // TEST UNIT READY until no status bit outside `flags` is set; returns every bit seen.
    unsigned scanner_ready(unsigned flags = READY);

    DeviceInfo info;
    unsigned status = READY;  // of the last command
    Sense sense;              // of the last command
    int focus = 0;            // lens position last read or set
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
