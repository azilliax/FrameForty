// SPDX-License-Identifier: GPL-2.0-only
// The Linux app's state and the jobs it runs through the engine's C interface (capi.h): a
// port of ScannerModel in the macOS and Windows apps. No widgets here, only GLib. Everything
// but the jobs' own work runs on the main thread.
#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../../engine/capi.h"

struct LogLine {
    int level;
    std::string text;
};

// Shared with a job's thread: the cancel flag.
struct Job {
    std::atomic<bool> cancelled{false};
};

// The settings of a scan or preview, taken on the main thread for a job to use.
struct ScanParams {
    bool preview = false, dust = false, color = false, keep_raw = false, slides_only = false;
    int dpi = 0, film = -1, rotate = 0;
    double exposure_ev = 0;
};

// Runs `f` on the main thread, in the order posted. From any thread.
void on_main(std::function<void()> f);

class Model {
public:
    Model();

    // ---- what the window sets (the callbacks run on the main thread)
    std::function<void()> changed;                // any state below
    std::function<void()> files_changed;          // files or shown (or the shown file's contents)
    std::function<void(const LogLine&)> logged;
    std::function<void(const std::string& title, const std::string& message)> error;

    // ---- settings (kept between launches: folder, simulate, simulate_strip, keep_raw)
    std::string folder;
    bool simulate = false, simulate_strip = false, keep_raw = false;
    std::string name;
    int film = -1;                // -1 auto, 0 slide, 1 negative
    int step = 1;                 // resolution: the scanner's maximum divided by this (1 = full)
    int rotate = 0;
    bool dust = true, color = true;
    int exposure_half_stops = 0;  // on top of the metered exposure; 0 = Auto. Not saved.
    void set_folder(const std::string& path);
    void save_settings();
    // For the snapshot hook: the simulator and a folder for this run only (not saved).
    void use_for_session(bool sim, bool strip, const std::string& scan_folder);

    // ---- state
    bool busy = false, batch = false;
    long batch_count = 0;
    std::string stage;
    double fraction = -1;
    std::string status_text = "Press Check to find the scanner.";
    std::string adapter_name;     // from the last check: "Mount" (slide mount adapter), "6Strip" (SA-21)
    // The last scanner's, kept after it goes so the menus don't change under the user: its
    // full resolution (the LS-40's until one has been found; the Resolution menu offers it
    // divided by 1 to 10) and its slide mount adapter (MA-20 on the LS-40, else MA-21).
    int max_dpi = 2900;
    std::string mount_adapter = "MA-20";
    static std::string mount_adapter_for(const std::string& scanner);
    std::deque<LogLine> log;
    std::string shown;            // the picture in the viewer, "" = none
    std::vector<std::string> files;  // recent pictures, newest first
    bool batch_available() const { return adapter_name == "Mount"; }

    // ---- actions
    void check();
    void preview() { scan(true); }
    void scan(bool preview = false);
    void load();
    void eject();
    void cancel();
    void set_batch(bool on);
    void process_file(const std::string& path);
    void show(const std::string& path);
    void refresh_files();
    void append(int level, const std::string& text);

private:
    using Work = std::function<void(const std::shared_ptr<Job>&)>;
    void run(const std::string& title, Work work, std::function<void()> then = nullptr);
    cs_connection connection() const;
    ScanParams scan_params(bool preview) const;
    void simple(const std::string& title, int (*call)(const cs_connection*, char*, int));
    void start_batch();
    void batch_loop(const std::shared_ptr<Job>& job, cs_connection conn, ScanParams p, const std::string& folder,
                    const std::string& name);
    int run_scan(const std::shared_ptr<Job>& job, const cs_connection& c, const ScanParams& p, const std::string& out,
                 cs_scan_result& result);
    void finish(int rc, const cs_scan_result& result);  // from the job's thread
    void failed(int rc, const std::string& message);
    void set_status(const cs_status& s);
    void notify() { if (changed) changed(); }

    std::shared_ptr<Job> job_;
    bool save_ = true;
};

std::string clean_name(const std::string& name);
std::string unique_name(const std::string& name, const std::string& folder);
