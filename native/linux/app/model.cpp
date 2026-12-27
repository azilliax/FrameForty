// SPDX-License-Identifier: GPL-2.0-only
// The Linux app's state and jobs (see model.hpp): settings, the engine calls on job threads,
// batch scanning and the list of recent scans.
#include "model.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <set>
#include <thread>

namespace {

// A GLib string, taken over and freed.
std::string take(char* s) {
    std::string out = s ? s : "";
    g_free(s);
    return out;
}

std::string join(const std::string& a, const std::string& b) { return take(g_build_filename(a.c_str(), b.c_str(), nullptr)); }
std::string base_name(const std::string& p) { return take(g_path_get_basename(p.c_str())); }
std::string stem_of(const std::string& name) {
    size_t dot = name.find_last_of('.');
    return dot == std::string::npos || dot == 0 ? name : name.substr(0, dot);
}
std::string lower(const std::string& s) { return take(g_utf8_strdown(s.c_str(), -1)); }
bool ends_with(const std::string& s, const char* e) { return g_str_has_suffix(s.c_str(), e); }

// The names of the files in `folder` (none if it can't be read).
std::vector<std::string> names_in(const std::string& folder) {
    std::vector<std::string> out;
    if (GDir* d = g_dir_open(folder.c_str(), 0, nullptr)) {
        while (const char* n = g_dir_read_name(d)) out.push_back(n);
        g_dir_close(d);
    }
    return out;
}

// ~/.config/frameforty/settings.ini (or XDG_CONFIG_HOME's).
std::string settings_path() {
    return take(g_build_filename(g_get_user_config_dir(), "frameforty", "settings.ini", nullptr));
}

// Previews (and a strip's survey) are only for looking at, so they don't go in the scans
// folder: they go here, and each preview replaces the last.
std::string fresh_preview_path() {
    std::string dir = take(g_build_filename(g_get_user_cache_dir(), "frameforty", "previews", nullptr));
    g_mkdir_with_parents(dir.c_str(), 0700);
    for (auto& n : names_in(dir))
        if (g_str_has_prefix(n.c_str(), "preview") && ends_with(n, ".png")) g_unlink(join(dir, n).c_str());
    return join(dir, "preview.png");
}

// The name when none is given: scan_YYYYMMDD_HHMMSS.
std::string default_name() {
    GDateTime* now = g_date_time_new_now_local();
    std::string s = take(g_date_time_format(now, "scan_%Y%m%d_%H%M%S"));
    g_date_time_unref(now);
    return s;
}

// What the engine's progress callback gets.
struct ProgressContext {
    std::shared_ptr<Job> job;
    std::function<void(const std::string&, double)> report;
};

// cs_progress_fn, on the job's thread: 0 cancels.
int on_progress(void* ctx, const char* stage, double fraction) {
    auto* p = static_cast<ProgressContext*>(ctx);
    if (p->job->cancelled) return 0;
    p->report(stage ? stage : "", fraction);
    return 1;
}

}  // namespace

void on_main(std::function<void()> f) {
    g_idle_add_full(
        G_PRIORITY_DEFAULT,
        [](gpointer p) -> gboolean {
            (*static_cast<std::function<void()>*>(p))();
            return G_SOURCE_REMOVE;
        },
        new std::function<void()>(std::move(f)), [](gpointer p) { delete static_cast<std::function<void()>*>(p); });
}

Model::Model() {
    GKeyFile* k = g_key_file_new();
    g_key_file_load_from_file(k, settings_path().c_str(), G_KEY_FILE_NONE, nullptr);  // none yet: the defaults
    folder = take(g_key_file_get_string(k, "FrameForty", "folder", nullptr));
    simulate = g_key_file_get_boolean(k, "FrameForty", "simulate", nullptr);
    simulate_strip = g_key_file_get_boolean(k, "FrameForty", "simulateStrip", nullptr);
    keep_raw = g_key_file_get_boolean(k, "FrameForty", "keepRaw", nullptr);
    g_key_file_unref(k);
    if (folder.empty()) {
        const char* pictures = g_get_user_special_dir(G_USER_DIRECTORY_PICTURES);
        folder = pictures ? join(pictures, "FrameForty") : join(join(g_get_home_dir(), "Pictures"), "FrameForty");
    }
    // The engine logs from any thread; lines are added on the main thread. The model is never
    // deleted, so `this` stays valid.
    cs_set_log_callback(
        [](void* ctx, int level, const char* message) {
            auto* m = static_cast<Model*>(ctx);
            on_main([m, level, text = std::string(message ? message : "")] { m->append(level, text); });
        },
        this);
}

// Writes the settings kept between launches (not during a snapshot run).
void Model::save_settings() {
    if (!save_) return;
    std::string path = settings_path(), dir = take(g_path_get_dirname(path.c_str()));
    g_mkdir_with_parents(dir.c_str(), 0700);
    GKeyFile* k = g_key_file_new();
    g_key_file_set_string(k, "FrameForty", "folder", folder.c_str());
    g_key_file_set_boolean(k, "FrameForty", "simulate", simulate);
    g_key_file_set_boolean(k, "FrameForty", "simulateStrip", simulate_strip);
    g_key_file_set_boolean(k, "FrameForty", "keepRaw", keep_raw);
    GError* e = nullptr;
    if (!g_key_file_save_to_file(k, path.c_str(), &e)) {
        append(CS_WARNING, std::string("Couldn't save the settings: ") + e->message);
        g_error_free(e);
    }
    g_key_file_unref(k);
}

void Model::set_folder(const std::string& path) {
    folder = path;
    save_settings();
    refresh_files();
    notify();
}

void Model::use_for_session(bool sim, bool strip, const std::string& scan_folder) {
    save_ = false;
    simulate = sim;
    simulate_strip = strip;
    if (!scan_folder.empty()) folder = scan_folder;
}

// Adds a line to the log, keeping the last 2000, and passes it to the window.
void Model::append(int level, const std::string& text) {
    log.push_back({level, text});
    if (log.size() > 2000) log.pop_front();
    if (logged) logged(log.back());
}

// ------------------------------------------------------------------ engine plumbing

// The scanner to use: USB, or the simulator (a slide, or a strip in the SA-21). The simulator is
// an LS-40 unless COOLSCAN_SIM_MODEL (read by the engine) says LS-50 or LS-5000.
cs_connection Model::connection() const {
    cs_connection c{};
    c.simulate = simulate;
    c.sim_frames = 1;
    c.sim_brightness = 1.6;
    c.sim_strip = simulate_strip;
    return c;
}

// Runs `work` off the main thread with the window marked busy, then `then` on the main thread
// once it isn't any more.
void Model::run(const std::string& title, Work work, std::function<void()> then) {
    if (busy) return;
    busy = true;
    stage = title;
    fraction = -1;
    auto job = job_ = std::make_shared<Job>();
    append(CS_INFO, "— " + title + " —");
    notify();
    std::thread([this, job, work = std::move(work), then = std::move(then)] {
        std::string problem;
        try {
            work(job);
        } catch (const std::exception& e) {
            problem = e.what();
        }
        on_main([this, then, problem] {
            busy = false;
            stage.clear();
            fraction = -1;
            job_.reset();
            refresh_files();
            notify();
            if (!problem.empty() && error) error("Something went wrong", problem);
            if (then) then();
        });
    }).detach();
}

// Asks the running job to stop: the engine sees it at its next progress call, a batch also
// between polls.
void Model::cancel() {
    if (!job_) return;
    job_->cancelled = true;
    stage = "Stopping…";
    fraction = -1;
    notify();
}

// An engine call failed: a short message when there's simply no scanner on USB (the engine's
// full text is in the log), the engine's own message otherwise.
void Model::failed(int rc, const std::string& message) {
    std::string title = "Something went wrong", text = message;
    if (rc == CS_NOT_FOUND) {
        status_text = "Scanner not found.";
        adapter_name.clear();
        title = "Scanner Not Found";
        text = "Connect the scanner, switch it on and wait about 30 seconds, then press Check.";
        notify();
    } else if (text.empty()) {
        text = "The scanner reported an error. The log has details.";
    }
    if (error) error(title, text);
}

// The slide mount adapter's name for a scanner name; "" (none found yet) counts as the LS-40.
std::string Model::mount_adapter_for(const std::string& scanner) {
    return scanner.empty() || scanner.find("LS-40") != std::string::npos ? "MA-20" : "MA-21";
}

// After a check found the scanner: notes its maximum resolution and slide mount adapter, and
// makes the Device Status line, e.g. "LS-40 ED · SA-21 strip · film loaded"; firmware and
// focus go to the log.
void Model::set_status(const cs_status& s) {
    std::string scanner = s.scanner, name = s.adapter_name;
    if (s.max_dpi > 0) max_dpi = s.max_dpi;
    mount_adapter = mount_adapter_for(scanner);
    append(CS_INFO, scanner + ", firmware " + s.firmware + "; " + s.adapter +
                        (s.focus >= 0 ? "; focus " + std::to_string(s.focus) : ""));
    if (g_str_has_prefix(scanner.c_str(), "Nikon ")) scanner = scanner.substr(6);
    std::string adapter = name == "Mount" ? mount_adapter + " slides" : name == "6Strip" ? "SA-21 strip"
                          : name.empty() ? "no adapter" : s.adapter;
    status_text = scanner + " · " + adapter + " · " + (s.film_loaded ? "film loaded" : "no film");
    adapter_name = name;
    notify();
}

// ------------------------------------------------------------------ actions

// Asks the scanner what it is and what's in it, for Device Status and the menus.
void Model::check() {
    auto conn = connection();
    run("Check", [this, conn](const std::shared_ptr<Job>&) {
        cs_status st{};
        int rc = cs_check(&conn, &st);
        on_main([this, rc, st] {
            if (rc == CS_OK) return set_status(st);
            status_text = rc == CS_NOT_FOUND ? "Scanner not found." : "Couldn't connect to the scanner.";
            adapter_name.clear();
            notify();
            failed(rc, st.error);
        });
    });
}

void Model::load() { simple("Load", cs_load); }
void Model::eject() { simple("Eject", cs_eject); }

// Runs an engine call that takes only the connection and an error buffer (eject, load); if it
// worked, checks again once the job has ended (check() does nothing while busy).
void Model::simple(const std::string& title, int (*call)(const cs_connection*, char*, int)) {
    auto conn = connection();
    auto ok = std::make_shared<bool>(false);
    run(title,
        [this, conn, call, ok](const std::shared_ptr<Job>&) {
            char err[512] = "";
            int rc = call(&conn, err, sizeof err);
            *ok = rc == CS_OK;
            if (rc != CS_OK) on_main([this, rc, e = std::string(err)] { failed(rc, e); });
        },
        [this, ok] { if (*ok) check(); });  // look again: film loaded or not
}

// The current settings for a scan or preview. A preview never processes, and with Auto it
// looks at the film as a slide.
ScanParams Model::scan_params(bool preview) const {
    ScanParams p;
    p.preview = preview;
    p.dpi = preview || step <= 1 ? 0 : max_dpi / step;
    p.film = preview && film < 0 ? 0 : film;
    p.rotate = rotate;
    p.dust = dust && !preview;
    p.color = color && !preview;
    p.keep_raw = keep_raw;
    p.exposure_ev = exposure_half_stops / 2.0;  // previews too, to see its effect
    return p;
}

// Runs one scan or preview through the engine (blocking: off the main thread).
int Model::run_scan(const std::shared_ptr<Job>& job, const cs_connection& c, const ScanParams& p, const std::string& out,
                    cs_scan_result& result) {
    cs_scan_request r{};
    r.preview = p.preview;
    r.dpi = p.dpi;
    r.film = p.film;
    r.rotate = p.rotate;
    r.infrared = p.dust;
    r.autofocus = -1;
    r.color = p.color;
    r.dust = p.dust;
    r.strip_preview = 1;
    r.keep_raw = p.keep_raw;
    r.exposure_ev = p.exposure_ev;
    r.out_path = out.c_str();
    r.slides_only = p.slides_only;
    ProgressContext ctx{job, [this, job](const std::string& s, double f) {
        on_main([this, job, s, f] {
            if (job->cancelled || job_ != job) return;
            stage = s;
            fraction = f;
            notify();
        });
    }};
    return cs_scan(&c, &r, on_progress, &ctx, &result);
}

// A job's end: shows the picture it made, or the error (none when cancelled).
void Model::finish(int rc, const cs_scan_result& result) {
    std::string path = result.show_path, err = result.error;
    on_main([this, rc, path, err] {
        if (rc == CS_OK) {
            if (!path.empty()) show(path);
        } else if (rc != CS_CANCELLED) {
            failed(rc, err);
        }
    });
}

// Scans (or previews) what's in the scanner with the current settings. A scan goes in the
// folder under the Name, or a dated name, made unique.
void Model::scan(bool preview) {
    if (busy) return;
    std::string out;
    if (preview) {
        out = fresh_preview_path();
    } else {
        if (g_mkdir_with_parents(folder.c_str(), 0755) != 0) {
            if (error) error("Can't Save Scans", "The folder " + folder + " can't be created. Choose another under Saved in.");
            return;
        }
        std::string n = clean_name(name);
        out = join(folder, unique_name(n.empty() ? default_name() : n, folder) + ".tif");
    }
    auto conn = connection();
    auto params = scan_params(preview);
    run(preview ? "Preview" : "Scan", [this, conn, params, out](const std::shared_ptr<Job>& job) {
        auto result = std::make_unique<cs_scan_result>();
        int rc = run_scan(job, conn, params, out, *result);
        finish(rc, *result);
    });
}

// Re-process a saved raw scan into NAME_final.tif, as `coolscan process` does.
void Model::process_file(const std::string& path) {
    std::string file = base_name(path), stem = lower(stem_of(file));
    for (const char* s : {"_final", "_ir", "_proof", "_mask"})
        if (ends_with(stem, s)) {
            if (error) error("Not a Raw Scan", file + " isn't a raw scan. Choose the scan itself (NAME.tif).");
            return;
        }
    cs_process_request r{};
    r.dust = dust;
    r.color = color;
    r.film = film;
    run("Process " + file, [this, r, path](const std::shared_ptr<Job>& job) {
        auto result = std::make_unique<cs_scan_result>();
        cs_process_request q = r;
        q.input = path.c_str();
        ProgressContext ctx{job, [this, job](const std::string& s, double f) {
            on_main([this, job, s, f] {
                if (job->cancelled || job_ != job) return;
                stage = s;
                fraction = f;
                notify();
            });
        }};
        int rc = cs_process(&q, on_progress, &ctx, result.get());
        finish(rc, *result);
    });
}

// ------------------------------------------------------------------ batch scanning

// Scanner > Batch Scan Slides: on starts watching for slides, off stops.
void Model::set_batch(bool on) {
    if (on) start_batch();
    else if (batch) cancel();
}

// Watches the scanner and scans each slide put in, with the settings as they are now, until
// stopped. Only with the slide mount adapter: checked before starting, on every poll and in every scan. A
// slide already in is scanned at once; after each scan the slide must be taken out before the
// next one counts, so none is scanned twice.
void Model::start_batch() {
    if (busy || batch || !batch_available()) return;
    if (g_mkdir_with_parents(folder.c_str(), 0755) != 0) {
        if (error) error("Can't Save Scans", "The folder " + folder + " can't be created. Choose another under Saved in.");
        return;
    }
    auto conn = connection();
    conn.sim_slide_feed = 1;  // the simulator takes each slide out and puts the next one in
    auto params = scan_params(false);
    params.slides_only = true;
    batch = true;
    batch_count = 0;
    run("Batch Scan",
        [this, conn, params, f = folder, n = clean_name(name)](const std::shared_ptr<Job>& job) {
            // Kept awake between scans too: a batch can wait a long time for the next slide.
            // Let go by the guard's destructor, so also if batch_loop throws.
            struct Awake {
                Awake() { cs_keep_awake(1); }
                ~Awake() { cs_keep_awake(0); }
            } awake;
            batch_loop(job, conn, params, f, n);
        },
        [this] {
            append(CS_INFO, "Batch scanning stopped: " + std::to_string(batch_count) + " slide(s) scanned.");
            batch = false;
            notify();
        });
}

// The batch's job thread: checks the adapter, then polls the scanner about once a second
// (cs_media_check) and scans each slide put in, until cancelled or something fails.
void Model::batch_loop(const std::shared_ptr<Job>& job, cs_connection conn, ScanParams p, const std::string& dir,
                       const std::string& n) {
    auto say = [&](const char* text) {
        on_main([this, job, s = std::string(text)] {
            if (job->cancelled) return;
            stage = s;
            fraction = -1;
            notify();
        });
    };
    auto pause = [&] {
        for (int i = 0; i < 10 && !job->cancelled; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    };
    auto fail = [&](int rc, const char* message) { on_main([this, rc, m = std::string(message)] { failed(rc, m); }); };

    say("Checking the scanner");
    cs_status st{};
    int rc = cs_check(&conn, &st);
    if (rc != CS_OK) return fail(rc, st.error);
    on_main([this, st] { set_status(st); });
    if (std::string(st.adapter_name) != "Mount") {
        std::string has = st.adapter_name[0] ? std::string("the ") + st.adapter : "no adapter";
        on_main([this, has] {
            const std::string& mount = mount_adapter;  // set_status above has run: on_main keeps order
            if (error)
                error("Batch Scanning Needs the Slide Adapter",
                      "Batch scanning works only with the " + mount + " slide mount adapter, and the scanner has " +
                          has + ". Put in the " + mount + ", press Check, then turn on batch scanning again.");
        });
        return;
    }

    bool wait_for_empty = false;  // after a scan: the slide must come out before the next one
    bool settled = true;          // a slide already in is scanned at once; one put in, after a second
    while (!job->cancelled) {
        cs_media m{};
        rc = cs_media_check(&conn, &m);
        if (job->cancelled) break;
        if (rc != CS_OK) return fail(rc, m.error);
        if (!m.film_loaded) {
            wait_for_empty = false;
            settled = false;
            say("Waiting for a slide");
            pause();
            continue;
        }
        if (wait_for_empty) {
            say("Take out the slide");
            pause();
            continue;
        }
        if (!settled) {  // just put in: let it settle, and look again before scanning
            settled = true;
            say("Slide in");
            pause();
            continue;
        }
        // The poll's adapter name is a quick look; "" (unread) is left to the scan's own check.
        std::string now = m.adapter_name;
        if (!now.empty() && now != "Mount") {
            on_main([this] {
                if (error) error("Batch Scanning Stopped",
                                 "The slide mount adapter (" + mount_adapter + ") was taken out, so batch scanning stopped.");
            });
            return;
        }
        std::string out = join(dir, unique_name(n.empty() ? default_name() : n, dir) + ".tif");
        say("Scanning");
        auto result = std::make_unique<cs_scan_result>();
        rc = run_scan(job, conn, p, out, *result);
        if (rc == CS_OK) {
            wait_for_empty = true;
            on_main([this, path = std::string(result->show_path)] {
                batch_count++;
                refresh_files();
                if (!path.empty()) show(path);
                notify();
            });
        } else if (rc == CS_CANCELLED) {
            return;
        } else if (rc == CS_NO_FILM) {  // taken out before the scan began: wait for it, or the next one
            on_main([this] { append(CS_WARNING, "The slide was taken out before it was scanned."); });
        } else {
            return fail(rc, result->error);
        }
    }
}

// ------------------------------------------------------------------ files

// Letters, digits, "-", "_" and "." only.
std::string clean_name(const std::string& name) {
    std::string out;
    if (!g_utf8_validate(name.c_str(), -1, nullptr)) return out;
    for (const char* p = name.c_str(); *p; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);
        // By length: GLib before 2.84 gives g_utf8_next_char() the type char*, not const char*.
        const char* next = g_utf8_next_char(p);
        if (g_unichar_isalnum(c) || c == '-' || c == '_' || c == '.') out.append(p, next - p);
    }
    return out;
}

// `name`, or name-2, name-3 … so no earlier scan is overwritten (a scan's files are NAME.tif
// / .png, NAME_<n>.tif and NAME[_n]_final / _ir / _proof / _survey / _mask).
std::string unique_name(const std::string& name, const std::string& folder) {
    auto existing = names_in(folder);
    auto taken = [&](const std::string& n) {
        std::string escaped = take(g_regex_escape_string(n.c_str(), -1));
        std::string pattern = "^" + escaped + "(\\.|_(\\d+|final|ir|proof|survey|mask)\\b)";
        GRegex* re = g_regex_new(pattern.c_str(), G_REGEX_CASELESS, GRegexMatchFlags(0), nullptr);
        bool hit = re && std::any_of(existing.begin(), existing.end(), [&](const std::string& e) {
            return g_utf8_validate(e.c_str(), -1, nullptr) && g_regex_match(re, e.c_str(), GRegexMatchFlags(0), nullptr);
        });
        if (re) g_regex_unref(re);
        return hit;
    };
    if (!taken(name)) return name;
    int k = 2;
    while (taken(name + "-" + std::to_string(k))) k++;
    return name + "-" + std::to_string(k);
}

// Lists the folder's pictures again, newest first, at most 60. Pictures worth showing: finished
// scans; not the infrared or mask files, and not a raw scan whose finished picture (NAME_final)
// is there too.
void Model::refresh_files() {
    auto names = names_in(folder);
    std::set<std::string> stems;
    for (auto& n : names) stems.insert(stem_of(n));
    std::vector<std::pair<gint64, std::string>> found;
    for (auto& n : names) {
        std::string stem = stem_of(n), ext = lower(n.substr(stem.size()));
        if (ext != ".png" && ext != ".jpg" && ext != ".tif" && ext != ".tiff") continue;
        if (ends_with(stem, "_ir") || ends_with(stem, "_mask") || ends_with(stem, "_proof")) continue;
        if (stems.count(stem + "_final")) continue;
        std::string path = join(folder, n);
        GStatBuf st;
        if (g_stat(path.c_str(), &st) != 0) continue;
        found.push_back({gint64(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec, path});
    }
    std::sort(found.rbegin(), found.rend());
    if (found.size() > 60) found.resize(60);
    std::vector<std::string> now;
    for (auto& f : found) now.push_back(f.second);
    if (now == files) return;
    files = std::move(now);
    if (files_changed) files_changed();
}

// Puts a picture in the viewer.
void Model::show(const std::string& path) {
    shown = path;
    if (files_changed) files_changed();
    notify();
}
