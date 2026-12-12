// SPDX-License-Identifier: GPL-2.0-only
#include "capi.h"

#include <cstring>

#include "jobs.hpp"

using namespace cs;

namespace {

void copy(char* dst, int len, const std::string& s) {
    if (!dst || len <= 0) return;
    std::strncpy(dst, s.c_str(), size_t(len) - 1);
    dst[len - 1] = '\0';
}

OpenOptions opts(const cs_connection* c) {
    OpenOptions o;
    if (c && c->simulate) {
        o.simulate = true;
        o.sim.n_frames = c->sim_frames > 0 ? c->sim_frames : 1;
        o.sim.brightness = c->sim_brightness > 0 ? c->sim_brightness : 1.6;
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

int cs_scan(const cs_connection* c, const cs_scan_request* r, cs_progress_fn progress, void* ctx, cs_scan_result* out) {
    std::memset(out, 0, sizeof *out);
    return guarded(out->error, sizeof out->error, [&] {
        ScanJob j;
        j.preview = r->preview != 0;
        if (r->dpi > 0) j.dpi = r->dpi;
        j.negative = r->negative != 0;
        j.rotate = r->rotate;
        j.infrared = r->infrared != 0;
        if (r->autofocus >= 0) j.autofocus = r->autofocus != 0;
        j.color = r->color != 0;
        j.proof = r->proof != 0;
        j.frame = r->frame;
        j.out = r->out_path ? r->out_path : "";
        Progress p;
        if (progress) p = [progress, ctx](const std::string& stage, double f) { return progress(ctx, stage.c_str(), f) != 0; };
        JobResult res = j.preview ? run_preview(opts(c), j, p) : run_scan(opts(c), j, p);
        copy(out->show_path, sizeof out->show_path, res.show);
        std::string files;
        for (auto& f : res.files) files += f + "\n";
        copy(out->files, sizeof out->files, files);
        out->width = res.width;
        out->height = res.height;
    });
}

}  // extern "C"
