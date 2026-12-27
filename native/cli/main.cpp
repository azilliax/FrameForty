// SPDX-License-Identifier: GPL-2.0-only
// coolscan-native: command-line front end of the C++ engine. Same commands, options and
// messages as the Python `coolscan` CLI, so the two can be compared on the same scans.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// (windows.h first)
#include <shellapi.h>
#pragma comment(lib, "shell32.lib")
#endif

#ifdef _WIN32
#include "../engine/driver.hpp"
#endif
#include "../engine/fileio.hpp"
#include "../engine/awake.hpp"
#include "../engine/jobs.hpp"
#include "../engine/process.hpp"

using namespace cs;

namespace {

// The command line, parsed: COMMAND, then options and positional arguments in any order.
struct Args {
    std::string command;
    std::vector<std::string> positional;
    std::map<std::string, std::string> opts;  // --name -> value ("1" for flags)
    std::vector<std::string> exposure;        // --exposure R G B (the one option with 3 values)
    bool has(const std::string& k) const { return opts.count(k) > 0; }
    std::string get(const std::string& k, const std::string& def = "") const {
        auto it = opts.find(k);
        return it == opts.end() ? def : it->second;
    }
};

const char* USAGE =
    "usage: coolscan-native COMMAND [options]\n"
    "commands: devices, probe, watch, preview, scan, strip, process, eject, load, reset,\n"
    "          driver status|install|remove (Windows: the scanner's WinUSB driver; administrator)\n"
    "common: --simulate [--sim-model LS-40|LS-50|LS-5000] [--sim-frames N] [--sim-no-film] [--sim-brightness X], -v, --trace,\n"
    "        --read-kb KB, --frame-offset UNITS\n"
    "preview/scan: -o FILE, --dpi N, --frame N, --frame-shift MM, --negative | --positive,\n"
    "        --autofocus | --no-autofocus, --focus N, --exposure R G B, --no-meter, --rotate 0|90|180|270,\n"
    "        --exposure-ev EV (adjust the metered exposure by -3..+3 stops)\n"
    "preview: --stretch (auto-levels instead of a plain gamma)\n"
    "scan:   --infrared, --depth 8|max, --samples N, --ae, --aewb, --proof, --dust, --color,\n"
    "        --meter-balance | --no-meter-balance (meter each channel on its own; default: with --color)\n"
    "strip:  as scan, plus --pictures 1,3 --survey-only --survey-dpi N --margin MM\n"
    "        (scan with the SA-21 and no --frame does the same)\n"
    "watch:  print what the scanner reports every second (Ctrl+C stops), --count N, --interval S\n"
    "process NAME.tif: -o FILE, --ir FILE, --no-dust, --no-color, --negative | --positive, --proof\n"
    "scan/process: --sensitivity X, --strength X, --saturation X, --save-mask\n";

// Options that take a value.
const char* VALUED[] = {"-o", "--out", "--dpi", "--frame", "--frame-shift", "--focus", "--rotate", "--read-kb",
                        "--frame-offset", "--sim-model", "--sim-frames", "--sim-brightness", "--depth", "--samples",
                        "--ir", "--sensitivity", "--strength", "--saturation", "--pictures", "--survey-dpi",
                        "--margin", "--sim-strip-opts", "--exposure-ev", "--count", "--interval"};

Args parse(int argc, char** argv) {
    Args a;
    if (argc < 2) throw std::invalid_argument(USAGE);
    a.command = argv[1];
    for (int i = 2; i < argc; i++) {
        std::string s = argv[i];
        if (s == "--exposure") {
            for (int k = 0; k < 3; k++) {
                if (++i >= argc) throw std::invalid_argument("--exposure needs 3 values");
                a.exposure.push_back(argv[i]);
            }
            continue;
        }
        bool valued = false;
        for (const char* v : VALUED) valued |= s == v;
        if (valued) {
            if (++i >= argc) throw std::invalid_argument(s + " needs a value");
            a.opts[s == "-o" ? "--out" : s] = argv[i];
        } else if (s.rfind("-", 0) == 0) {
            a.opts[s == "-v" ? "--verbose" : s] = "1";
        } else {
            a.positional.push_back(s);
        }
    }
    return a;
}

OpenOptions open_options(const Args& a) {
    OpenOptions o;
    o.simulate = a.has("--simulate");
    o.sim.film = !a.has("--sim-no-film");
    o.sim.model = a.get("--sim-model", "LS-40");
    o.sim.n_frames = std::atoi(a.get("--sim-frames", "1").c_str());
    o.sim.brightness = std::atof(a.get("--sim-brightness", "1.6").c_str());
    // Hidden options for testing: a simulated strip in the SA-21 (6 windows), and its shape
    // as "key=value,..." (StripModel::parse).
    if (a.has("--sim-strip") || a.has("--sim-strip-opts")) {
        o.sim.n_frames = 6;
        o.sim.strip = StripModel::parse(a.get("--sim-strip-opts"));
    }
    o.trace = a.has("--trace") || a.has("--verbose");
    if (a.has("--read-kb")) o.read_kb = std::atoi(a.get("--read-kb").c_str());
    if (a.has("--frame-offset")) o.frame_offset = std::atoi(a.get("--frame-offset").c_str());
    return o;
}

ScanJob job_from_args(const Args& a, bool preview) {
    ScanJob j;
    j.preview = preview;
    if (a.has("--dpi")) j.dpi = std::atoi(a.get("--dpi").c_str());
    if (a.has("--negative")) j.negative = true;
    if (a.has("--positive")) j.negative = false;
    j.dust = a.has("--dust");
    j.sensitivity = std::atof(a.get("--sensitivity", "1").c_str());
    j.strength = std::atof(a.get("--strength", "1").c_str());
    j.saturation = std::atof(a.get("--saturation", "1").c_str());
    j.save_mask = a.has("--save-mask");
    j.rotate = std::atoi(a.get("--rotate", "0").c_str());
    j.infrared = a.has("--infrared");
    if (a.has("--autofocus")) j.autofocus = true;
    if (a.has("--no-autofocus")) j.autofocus = false;
    if (a.has("--focus")) j.focus = std::atoi(a.get("--focus").c_str());
    if (a.exposure.size() == 3) {
        std::array<double, 3> e;
        for (int k = 0; k < 3; k++) e[size_t(k)] = std::atof(a.exposure[size_t(k)].c_str());
        j.exposure = e;
    }
    j.exposure_ev = std::atof(a.get("--exposure-ev", "0").c_str());
    j.meter = !a.has("--no-meter");
    if (a.has("--meter-balance")) j.meter_balance = true;
    if (a.has("--no-meter-balance")) j.meter_balance = false;
    j.color = a.has("--color");
    j.depth = a.get("--depth", "max") == "8" ? 8 : 0;
    j.samples = std::atoi(a.get("--samples", "1").c_str());
    j.frame = std::atoi(a.get("--frame", "0").c_str());
    j.frame_shift_mm = std::atof(a.get("--frame-shift", "0").c_str());
    j.ae = a.has("--ae");
    j.aewb = a.has("--aewb");
    j.proof = a.has("--proof");
    j.stretch = a.has("--stretch");
    j.out = a.get("--out");
    std::string pics = a.get("--pictures");
    for (size_t i = 0; i < pics.size();) {
        size_t c = pics.find(',', i);
        std::string v = pics.substr(i, c == std::string::npos ? std::string::npos : c - i);
        if (!v.empty()) j.pictures.insert(std::atoi(v.c_str()));
        i = c == std::string::npos ? pics.size() : c + 1;
    }
    j.survey_only = a.has("--survey-only");
    if (a.has("--survey-dpi")) j.survey_dpi = std::atoi(a.get("--survey-dpi").c_str());
    j.margin_mm = std::atof(a.get("--margin", "0.5").c_str());
    return j;
}

int cmd_process(const Args& a) {
    if (a.positional.size() != 1) throw std::invalid_argument("process needs one scan: process NAME.tif");
    ProcessJob j;
    j.input = a.positional[0];
    j.ir = a.get("--ir");
    j.out = a.get("--out");
    j.dust = !a.has("--no-dust");
    j.color = !a.has("--no-color");
    if (a.has("--negative")) j.negative = true;
    if (a.has("--positive")) j.negative = false;
    j.sensitivity = std::atof(a.get("--sensitivity", "1").c_str());
    j.strength = std::atof(a.get("--strength", "1").c_str());
    j.saturation = std::atof(a.get("--saturation", "1").c_str());
    j.save_mask = a.has("--save-mask");
    j.proof = a.has("--proof");
    std::unique_ptr<KeepAwake> awake = std::make_unique<KeepAwake>("processing");
    process_file(j);
    return 0;
}

int cmd_devices() {
    auto devs = find_devices();
    if (devs.empty()) {
        std::printf("No Nikon Coolscan found on USB.\n");
        return 1;
    }
    for (auto& d : devs) std::printf("%s: USB %04x:%04x, %s\n", d.name.c_str(), NIKON_VID, d.pid, d.location.c_str());
    return 0;
}

int cmd_probe(const Args& a) {
    auto cs = open_scanner(open_options(a));
    const DeviceInfo& i = cs->info;
    std::printf("Scanner       : %s %s (firmware %s), model %s\n", i.vendor.c_str(), i.product.c_str(), i.revision.c_str(), i.model.c_str());
    std::printf("Bit depth     : up to %d bits per channel\n", i.maxbits);
    std::printf("Resolution X  : optical %d, %d-%d dpi\n", i.resx_optical, i.resx_min, i.resx_max);
    std::printf("Resolution Y  : optical %d, %d-%d dpi\n", i.resy_optical, i.resy_min, i.resy_max);
    std::printf("Scan area     : %d x %d px at %d dpi (%.1f x %.1f mm)\n", i.boundaryx, i.boundaryy, i.resx_max,
                i.boundaryx * i.unit_mm(), i.boundaryy * i.unit_mm());
    std::printf("Adapter       : %s%s\n", i.adapter_desc().c_str(),
                i.adapter.empty() ? "" : (" (firmware name '" + i.adapter + "')").c_str());
    std::printf("Frames        : %d (adapter-dependent), frame offset %d\n", i.n_frames, i.frame_offset);
    std::printf("Focus range   : %d-%d\n", i.focus_min, i.focus_max);
    bool film = cs->film_present();
    std::printf("Film loaded   : %s\n", film ? "yes" : "no");
    if (film) {
        try {
            std::printf("Focus position: %d\n", cs->read_focus());
        } catch (const CoolscanError& e) {
            std::printf("Focus position: unavailable (%s)\n", e.what());
        }
    }
    if (a.has("--verbose")) std::printf("Inquiry page C1: %s\n", hex(i.raw_c1, 1000).c_str());
    return 0;
}

// Windows: the scanner's WinUSB driver (driver.hpp). install / remove need an
// administrator prompt.
int cmd_driver(const Args& a) {
#ifdef _WIN32
    std::string what = a.positional.empty() ? "status" : a.positional[0];
    if (what == "status") {
        DriverStatus s = driver_status();
        std::printf("%s\n", s.describe().c_str());
        return s.state == DriverState::WinUsb ? 0 : 1;
    }
    if (what == "install" || what == "remove") {
        if (!is_elevated()) {
            std::fprintf(stderr, "Error: %s the scanner driver needs administrator rights: run this from a "
                                 "Command Prompt opened with \"Run as administrator\".\n",
                         what == "install" ? "Installing" : "Removing");
            return 1;
        }
        std::printf("%s\n", (what == "install" ? install_driver() : remove_driver()).c_str());
        return 0;
    }
    throw std::invalid_argument("driver: status, install or remove");
#else
    (void)a;
    std::printf("No driver needed on this system.\n");
    return 0;
#endif
}

// For finding out what the scanner reports as film goes in and out (batch scanning relies
// on it): one line per poll, with the raw TEST UNIT READY sense, the adapter and film state,
// as the app's batch mode sees them (check_media).
int cmd_watch(const Args& a) {
    OpenOptions o = open_options(a);
    int count = std::atoi(a.get("--count", "0").c_str());
    double interval = std::atof(a.get("--interval", "1").c_str());
    if (interval < 0.1) interval = 0.1;
    double t0 = now_s();
    for (int i = 0; count <= 0 || i < count; i++) {
        if (i) sleep_s(interval);
        std::string line;
        try {
            auto cs = connect_scanner(o);
            cs->issue(Bytes(6, 0), {}, 0, false);  // TEST UNIT READY (opcode 0)
            Sense s = cs->sense;
            line = strf("TUR %02x-%02x-%02x-%02x", s.key, s.asc, s.ascq, s.info);
            std::string adapter;
            try {
                adapter = cs->query_adapter();
            } catch (const CoolscanError& e) {
                adapter = std::string("? (") + e.what() + ")";
            }
            bool film = cs->film_present();
            line += strf("  adapter '%s'  film %s", adapter.c_str(), film ? "yes" : "no");
        } catch (const std::exception& e) {
            line = std::string("error: ") + e.what();
        }
        std::printf("%7.1f s  %s\n", now_s() - t0, line.c_str());
        std::fflush(stdout);
    }
    return 0;
}

int cmd_simple(const Args& a, const std::string& action) {
    auto cs = open_scanner(open_options(a));
    if (action == "eject") cs->eject();
    else if (action == "load") cs->load();
    else cs->reset();
    std::printf("%s: done\n", action.c_str());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    // The engine works in UTF-8: take the arguments as Unicode (argv is in the ANSI code
    // page, which can't hold every file name) and print UTF-8 to the console.
    SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> utf8_args;
    std::vector<char*> utf8_argv;
    if (wchar_t** wargv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        for (int i = 0; i < argc; i++) {
            int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
            std::string s8(size_t(n > 0 ? n - 1 : 0), '\0');
            if (n > 1) WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, &s8[0], n, nullptr, nullptr);
            utf8_args.push_back(s8);
        }
        LocalFree(wargv);
        for (auto& s8 : utf8_args) utf8_argv.push_back(&s8[0]);
        argv = utf8_argv.data();
    }
#endif
    // Exit status: 0 done, 1 error (or no scanner found, driver not attached), 2 bad command
    // line, 3 no film.
    try {
        Args a = parse(argc, argv);
        if (a.has("--verbose")) set_log_level(Level::Debug);
        if (a.command == "devices") return cmd_devices();
        if (a.command == "driver") return cmd_driver(a);
        if (a.command == "probe") return cmd_probe(a);
        if (a.command == "watch") return cmd_watch(a);
        if (a.command == "preview") { run_preview(open_options(a), job_from_args(a, true)); return 0; }
        if (a.command == "process") return cmd_process(a);
        if (a.command == "strip") {
            if (a.has("--frame") || a.has("--frame-shift")) throw std::invalid_argument("strip scans whole pictures: no --frame");
            run_strip(open_options(a), job_from_args(a, false));
            return 0;
        }
        if (a.command == "scan") { run_scan(open_options(a), job_from_args(a, false)); return 0; }
        if (a.command == "eject" || a.command == "load" || a.command == "reset") return cmd_simple(a, a.command);
        std::fprintf(stderr, "%s", USAGE);
        return 2;
    } catch (const NoFilmError& e) {
        std::fprintf(stderr, "No film: %s\n", e.what());
        return 3;
    } catch (const std::invalid_argument& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 2;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Error: %s\n", e.what());
        return 1;
    }
}
