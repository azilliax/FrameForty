// SPDX-License-Identifier: GPL-2.0-only
#include "capi.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>

#include "awake.hpp"
#ifdef _WIN32
#include "driver.hpp"
#endif
#include "jobs.hpp"
#include "process.hpp"

using namespace cs;

namespace {

// `s` into a caller's buffer of `len` bytes, cut to fit, always NUL-terminated.
void copy(char* dst, int len, const std::string& s) {
    if (!dst || len <= 0) return;
    std::strncpy(dst, s.c_str(), size_t(len) - 1);
    dst[len - 1] = '\0';
}

// The simulated slide feed (cs_connection.sim_slide_feed): media checks since the last scan,
// -1 before the first. The slide stays in for 2 checks, is out for 3, then the next is in.
std::atomic<int> feed_checks{-1};

bool feed_film() {
    int n = feed_checks.load();
    return n < 0 || n <= 2 || n > 5;
}

// The engine's options for a cs_connection (NULL: the scanner on USB).
OpenOptions opts(const cs_connection* c) {
    OpenOptions o;
    if (c && c->simulate) {
        o.simulate = true;
        o.sim.n_frames = c->sim_frames > 0 ? c->sim_frames : 1;
        o.sim.brightness = c->sim_brightness > 0 ? c->sim_brightness : 1.6;
        if (c->sim_strip) {
            o.sim.n_frames = 6;
            o.sim.strip = StripModel{};
        }
        if (c->sim_slide_feed) o.sim.film = feed_film();
        // For trying the apps with another model (slides only): LS-40 (default), LS-50, LS-5000.
        if (const char* m = std::getenv("COOLSCAN_SIM_MODEL"); m && *m) o.sim.model = m;
    }
    return o;
}

// Runs `f`, turning exceptions into return codes and an error message.
template <class F>
int guarded(char* error, int error_len, F f) {
    try {
        f();
        return CS_OK;
    } catch (const Cancelled&) {
        copy(error, error_len, "Cancelled.");
        return CS_CANCELLED;
    } catch (const DeviceNotFound& e) {
        copy(error, error_len, e.what());
        logf(Level::Info, "%s", e.what());
        return CS_NOT_FOUND;
    } catch (const NoFilmError& e) {
        copy(error, error_len, std::string("No film: ") + e.what());
        return CS_NO_FILM;
    } catch (const std::exception& e) {
        copy(error, error_len, e.what());
        logf(Level::Error, "%s", e.what());
        return CS_ERROR;
    }
}

}  // namespace

extern "C" {

void cs_set_log_callback(cs_log_fn fn, void* ctx) {
    if (!fn) {
        set_log_sink(nullptr);
        return;
    }
    set_log_sink([fn, ctx](Level l, const std::string& m) { fn(ctx, int(l), m.c_str()); });
}

void cs_set_verbose(int on) { set_log_level(on ? Level::Debug : Level::Info); }

int cs_list_devices(char* out, int out_len) {
    try {
        std::string s;
        auto devs = find_devices();
        for (auto& d : devs) s += strf("%s: USB %04x:%04x, %s\n", d.name.c_str(), NIKON_VID, d.pid, d.location.c_str());
        copy(out, out_len, s);
        return int(devs.size());
    } catch (const std::exception& e) {
        copy(out, out_len, e.what());
        return -1;
    }
}

int cs_check(const cs_connection* c, cs_status* out) {
    std::memset(out, 0, sizeof *out);
    out->focus = -1;
    return guarded(out->error, sizeof out->error, [&] {
        auto cs = open_scanner(opts(c));
        const DeviceInfo& i = cs->info;
        copy(out->scanner, sizeof out->scanner, i.vendor + " " + i.product);
        copy(out->firmware, sizeof out->firmware, i.revision);
        copy(out->adapter, sizeof out->adapter, i.adapter_desc());
        copy(out->adapter_name, sizeof out->adapter_name, i.adapter);
        out->is_strip_adapter = i.is_strip_adapter();
        out->max_dpi = i.resx_max;
        out->min_dpi = i.resx_min;
        out->max_bits = i.maxbits;
        out->frames = i.n_frames;
        out->film_loaded = cs->film_present();
        if (out->film_loaded) {
            try {
                out->focus = cs->read_focus();
            } catch (const CoolscanError&) {
            }
        }
    });
}

int cs_eject(const cs_connection* c, char* error, int error_len) {
    return guarded(error, error_len, [&] {
        open_scanner(opts(c))->eject();
        logf(Level::Info, "Ejected.");
    });
}

int cs_load(const cs_connection* c, char* error, int error_len) {
    return guarded(error, error_len, [&] {
        open_scanner(opts(c))->load();
        logf(Level::Info, "Loaded.");
    });
}

int cs_media_check(const cs_connection* c, cs_media* out) {
    std::memset(out, 0, sizeof *out);
    return guarded(out->error, sizeof out->error, [&] {
        if (c && c->simulate && c->sim_slide_feed && feed_checks.load() >= 0) feed_checks++;
        MediaState m = check_media(opts(c));
        copy(out->adapter_name, sizeof out->adapter_name, m.adapter);
        out->film_loaded = m.film;
    });
}

void cs_keep_awake(int on) {
    static std::mutex m;
    static std::unique_ptr<KeepAwake> awake;
    std::lock_guard<std::mutex> lock(m);
    if (on && !awake) awake = std::make_unique<KeepAwake>("batch scanning");
    if (!on) awake.reset();
}

int cs_scan(const cs_connection* c, const cs_scan_request* r, cs_progress_fn progress, void* ctx, cs_scan_result* out) {
    std::memset(out, 0, sizeof *out);
    return guarded(out->error, sizeof out->error, [&] {
        ScanJob j;
        j.preview = r->preview != 0;
        if (r->dpi > 0) j.dpi = r->dpi;
        if (r->film >= 0) j.negative = r->film == 1;
        j.dust = r->dust != 0;
        j.rotate = r->rotate;
        j.infrared = r->infrared != 0;
        if (r->autofocus >= 0) j.autofocus = r->autofocus != 0;
        j.color = r->color != 0;
        j.proof = r->proof != 0;
        j.frame = r->frame;
        j.strip_preview = r->strip_preview != 0;
        j.keep_raw = r->keep_raw != 0;
        j.exposure_ev = r->exposure_ev;
        if (r->pictures)
            for (const char* p = r->pictures; *p;) {
                char* e;
                long v = std::strtol(p, &e, 10);
                if (e == p) {
                    p++;
                    continue;
                }
                j.pictures.insert(int(v));
                p = e;
            }
        j.out = r->out_path ? r->out_path : "";
        if (r->slides_only) j.require_adapter = "Mount";
        Progress p;
        if (progress) p = [progress, ctx](const std::string& stage, double f) { return progress(ctx, stage.c_str(), f) != 0; };
        JobResult res = j.preview ? run_preview(opts(c), j, p) : run_scan(opts(c), j, p);
        copy(out->show_path, sizeof out->show_path, res.show);
        std::string files;
        for (auto& f : res.files) files += f + "\n";
        copy(out->files, sizeof out->files, files);
        out->width = res.width;
        out->height = res.height;
        copy(out->film, sizeof out->film, res.film);
        // A slide was scanned: the simulated feed takes it out after the next few checks.
        if (c && c->simulate && c->sim_slide_feed && !j.preview) feed_checks = 0;
    });
}

int cs_process(const cs_process_request* r, cs_progress_fn progress, void* ctx, cs_scan_result* out) {
    std::memset(out, 0, sizeof *out);
    return guarded(out->error, sizeof out->error, [&] {
        ProcessJob j;
        j.input = r->input ? r->input : "";
        j.dust = r->dust != 0;
        j.color = r->color != 0;
        if (r->film >= 0) j.negative = r->film == 1;
        j.proof = r->proof != 0;
        Progress p;
        if (progress) p = [progress, ctx](const std::string& stage, double f) { return progress(ctx, stage.c_str(), f) != 0; };
        KeepAwake awake("processing");
        std::string show;
        auto files = process_file(j, &show, p);
        copy(out->show_path, sizeof out->show_path, show);
        std::string list;
        for (auto& f : files) list += f + "\n";
        copy(out->files, sizeof out->files, list);
    });
}

#ifdef _WIN32

int cs_driver_status(char* text, int text_len) {
    try {
        DriverStatus s = driver_status();
        copy(text, text_len, s.describe());
        switch (s.state) {
        case DriverState::NoDevice: return CS_DRIVER_NO_DEVICE;
        case DriverState::None: return CS_DRIVER_NONE;
        case DriverState::WinUsb: return CS_DRIVER_WINUSB;
        case DriverState::Other: return CS_DRIVER_OTHER;
        }
        return CS_DRIVER_NO_DEVICE;
    } catch (const std::exception& e) {
        copy(text, text_len, e.what());
        return -1;
    }
}

int cs_is_elevated(void) { return is_elevated() ? 1 : 0; }

int cs_driver_install(char* message, int message_len) {
    std::string done;
    int rc = guarded(message, message_len, [&] { done = install_driver(); });
    if (rc == CS_OK) copy(message, message_len, done);
    return rc;
}

int cs_driver_remove(char* message, int message_len) {
    std::string done;
    int rc = guarded(message, message_len, [&] { done = remove_driver(); });
    if (rc == CS_OK) copy(message, message_len, done);
    return rc;
}

#else  // macOS and Linux: the scanner needs no driver

int cs_driver_status(char* text, int text_len) {
    copy(text, text_len, "No driver needed on this system.");
    return CS_DRIVER_NOT_NEEDED;
}

int cs_is_elevated(void) { return 0; }

int cs_driver_install(char* message, int message_len) {
    copy(message, message_len, "No driver needed on this system.");
    return CS_OK;
}

int cs_driver_remove(char* message, int message_len) {
    copy(message, message_len, "No driver needed on this system.");
    return CS_OK;
}

#endif

}  // extern "C"
