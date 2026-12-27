// SPDX-License-Identifier: GPL-2.0-only
// Engine tests (no test framework needed): run with `make test`. They run against the
// simulated scanner (LS-40 unless a test names another model).
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <chrono>
#include <filesystem>
#include <tuple>
#include <vector>

#include "../engine/capi.h"
#include "../engine/deflate.hpp"
#include "../engine/fileio.hpp"
#include "../engine/jobs.hpp"
#include "../engine/simulator.hpp"

using namespace cs;

// CHECK records a failure and carries on; test() runs one named test and reports it.
static int g_failed = 0, g_run = 0;
#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::printf("    FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
            ok = false;                                                                   \
        }                                                                                 \
    } while (0)

static void test(const char* name, const std::function<void(bool&)>& f) {
    bool ok = true;
    g_run++;
    try {
        f(ok);
    } catch (const std::exception& e) {
        std::printf("    exception: %s\n", e.what());
        ok = false;
    }
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", name);
    if (!ok) g_failed++;
}

static std::unique_ptr<Coolscan> sim(SimOptions o = {}) {
    OpenOptions oo;
    oo.simulate = true;
    oo.sim = o;
    return open_scanner(oo);
}

// A file in the system's temporary folder, unique to this run.
static std::string tmp(const char* name) {
    static const std::string run = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count() % 1000000007);
    return (std::filesystem::temp_directory_path() / ("coolscan-native-test-" + run + "-" + name)).u8string();
}

int main() {
    set_log_level(Level::Warning);

    test("open and identify the simulated LS-40", [](bool& ok) {
        auto cs = sim();
        CHECK(cs->info.model == "LS40");
        CHECK(cs->info.maxbits == 12);
        CHECK(cs->info.resx_max == 2900 && cs->info.resx_min == 145);
        CHECK(cs->info.adapter == "Mount");
        CHECK(cs->film_present());
        CHECK(cs->info.resolutions().front() == 2900);
    });

    test("scan geometry before the scanner's details are read: an error, not a division by 0", [](bool& ok) {
        Coolscan cs(std::make_unique<SimulatedScanner>());
        bool threw = false;
        try {
            cs.geometry(ScanSettings{});
        } catch (const CoolscanError&) {
            threw = true;
        }
        CHECK(threw);
    });

    test("open and identify the simulated LS-50 and LS-5000 (MA-21, 4000 dpi)", [](bool& ok) {
        for (auto [name, model, bits] : {std::tuple{"LS-50", "LS50", 14}, std::tuple{"LS-5000", "LS5000", 16}}) {
            SimOptions o;
            o.model = name;
            auto cs = sim(o);
            CHECK(cs->info.model == model);
            CHECK(cs->info.maxbits == bits);
            CHECK(cs->info.resx_max == 4000 && cs->info.resx_min == 200);
            CHECK(cs->info.adapter == "Mount");
            CHECK(cs->info.adapter_desc() == "MA-21 slide mount adapter");
        }
        CHECK(sim()->info.adapter_desc() == "MA-20 slide mount adapter");
    });

    test("the apps' resolutions (max / 1..10) are scanned as given, on every model", [](bool& ok) {
        for (const char* name : {"LS-40", "LS-50", "LS-5000"}) {
            SimOptions o;
            o.model = name;
            auto cs = sim(o);
            for (int n = 1; n <= 10; n++) {
                ScanSettings s;
                s.resolution = cs->info.resx_max / n;
                CHECK(cs->geometry(s).real_resx == *s.resolution);
            }
        }
    });

    test("LS-50 / LS-5000: a full-depth scan with dust removal and colour correction", [](bool& ok) {
        for (const char* name : {"LS-50", "LS-5000"}) {
            OpenOptions oo;
            oo.simulate = true;
            oo.sim.model = name;
            oo.sim.brightness = 1.6;
            ScanJob j;
            j.dpi = 800;
            j.dust = j.color = true;
            j.out = tmp((std::string(name) + ".tif").c_str());
            JobResult r = run_scan(oo, j);
            cs::Image fin = cs::read_tiff(cs::path_stem(j.out) + "_final.tif");
            CHECK(fin.w == 800 && fin.c == 3);
            for (const char* f : {".tif", "_ir.tif", "_final.tif"}) std::remove((cs::path_stem(j.out) + f).c_str());
        }
    });

    test("LS-50 / LS-5000: the simulator takes slides only (no SA-21)", [](bool& ok) {
        SimOptions o;
        o.model = "LS-50";
        o.n_frames = 6;
        bool refused = false;
        try { sim(o); } catch (const std::invalid_argument&) { refused = true; }
        CHECK(refused);
    });

    test("strip adapter: frame offset is the firmware's slot (boundaryy)", [](bool& ok) {
        SimOptions o;
        o.n_frames = 6;
        auto cs = sim(o);
        CHECK(cs->info.is_strip_adapter());
        CHECK(cs->info.frame_offset == sim_model("LS-40")->boundary_y);
    });

    test("scan reads whole lines in batches, with DMA-burst short reads", [](bool& ok) {
        SimOptions o;
        o.burst = 4094;
        auto cs = sim(o);
        ScanSettings s;
        s.resolution = 725;
        s.depth = 12;
        Geometry g;
        Image img = read_scan(*cs, s, &g);
        CHECK(img.h == g.height && img.w == g.width && img.c == 3 && img.bits == 16);
        CHECK(g.height == 1062);
        CHECK(cs->lines_per_read(g, s) > 1);
    });

    test("odd-width 8-bit lines carry a pad byte per plane", [](bool& ok) {
        auto cs = sim();
        ScanSettings s;
        s.resolution = 263;  // 2900 / 11 = 263 px: odd
        s.depth = 8;
        Geometry g;
        Image img = read_scan(*cs, s, &g);
        CHECK(g.width % 2 == 1 && g.odd_padding == 1);
        CHECK(img.bits == 8);
        // the synthetic slide is a smooth sine: no pad byte may leak in as a step
        int jumps = 0;
        for (int x = 1; x < img.w; x++) jumps += std::abs(int(img.at(10, x, 0)) - int(img.at(10, x - 1, 0))) > 20;
        CHECK(jumps == 0);
    });

    test("no film: the scan refuses with NoFilmError", [](bool& ok) {
        SimOptions o;
        o.film = false;
        auto cs = sim(o);
        ScanSettings s;
        bool thrown = false;
        try { read_scan(*cs, s); } catch (const NoFilmError&) { thrown = true; }
        CHECK(thrown);
    });

    test("past the end of a strip: no film at that frame", [](bool& ok) {
        SimOptions o;
        o.n_frames = 6;
        o.film_frames = 4;
        auto cs = sim(o);
        ScanSettings s;
        s.frame = 5;
        s.preview = true;
        bool thrown = false;
        try { read_scan(*cs, s); } catch (const NoFilmError& e) { thrown = std::string(e.what()).find("frame 5") != std::string::npos; }
        CHECK(thrown);
    });

    test("cancel stops between READs and leaves the scanner usable", [](bool& ok) {
        auto cs = sim();
        ScanSettings s;
        s.resolution = 1450;
        s.depth = 12;
        int calls = 0;
        bool cancelled = false;
        try {
            read_scan(*cs, s, nullptr, [&](const std::string&, double) { return ++calls < 3; });
        } catch (const Cancelled&) { cancelled = true; }
        CHECK(cancelled);
        // the next command works (the simulator is strict about framing)
        CHECK(cs->film_present());
        ScanSettings p;
        p.preview = true;
        Image img = read_scan(*cs, p);
        CHECK(img.h > 0);
    });

    test("metering keeps highlights below clipping", [](bool& ok) {
        SimOptions o;
        o.brightness = 1.6;  // the default exposure would clip
        auto cs = sim(o);
        ScanSettings s;
        s.resolution = 725;
        RunOptions r;
        Image img = run_scan(*cs, s, r);
        auto clip = clipped_fraction(img);
        CHECK(clip[0] < 0.001 && clip[1] < 0.001 && clip[2] < 0.001);
        CHECK(s.exposure_rgb[0] < 1200);
    });

    test("exposure adjustment scales the metered exposure by 2^EV", [](bool& ok) {
        auto mean = [](const Image& img) {
            double sum = 0;
            for (auto v : img.px) sum += v;
            return sum / double(img.px.size());
        };
        auto scan = [](double ev, std::array<double, 3>& exposure) {
            SimOptions o;
            o.brightness = 1.6;
            auto cs = sim(o);
            ScanSettings s;
            s.resolution = 290;
            RunOptions r;
            r.exposure_ev = ev;
            Image img = run_scan(*cs, s, r);
            exposure = s.exposure_rgb;
            return img;
        };
        std::array<double, 3> e0, eminus, eplus;
        Image i0 = scan(0, e0), iminus = scan(-1, eminus), iplus = scan(0.5, eplus);
        for (int k = 0; k < 3; k++) {
            CHECK(std::fabs(eminus[size_t(k)] / e0[size_t(k)] - 0.5) < 1e-9);
            CHECK(std::fabs(eplus[size_t(k)] / e0[size_t(k)] - std::sqrt(2.0)) < 1e-9);
        }
        double r = mean(iminus) / mean(i0);  // linear data: half the light, half the values
        CHECK(r > 0.45 && r < 0.55);
        CHECK(mean(iplus) > mean(i0) * 1.2);
        bool threw = false;
        try {
            std::array<double, 3> e;
            scan(4, e);
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        CHECK(threw);
    });

    test("autofocus reads the position back", [](bool& ok) {
        auto cs = sim();
        ScanSettings s;
        s.preview = true;
        s.autofocus = true;
        read_scan(*cs, s);
        CHECK(cs->focus == 731);
    });

    test("TIFF round trip (16-bit RGB, 8-bit grey, description, dpi, ICC)", [](bool& ok) {
        Image a(37, 53, 3, 16);
        for (size_t i = 0; i < a.px.size(); i++) a.px[i] = uint16_t(i * 2654435761u >> 16);
        std::string p = tmp("a.tif");
        write_tiff(p, a, {"hello; 2900 dpi", 2900, Bytes{1, 2, 3, 4, 5}});
        TiffMeta m;
        Image b = read_tiff(p, &m);
        CHECK(b.h == a.h && b.w == a.w && b.c == 3 && b.bits == 16 && b.px == a.px);
        CHECK(m.description == "hello; 2900 dpi" && m.dpi == 2900 && (m.icc == Bytes{1, 2, 3, 4, 5}));
        Image g(400, 900, 1, 8);  // several strips
        for (size_t i = 0; i < g.px.size(); i++) g.px[i] = uint16_t(i % 251);
        write_tiff(p, g, {"x", 0, {}});
        Image h = read_tiff(p, &m);
        CHECK(h.c == 1 && h.bits == 8 && h.px == g.px && m.description == "x");
        std::remove(p.c_str());
    });

    test("percentile matches numpy's linear interpolation", [](bool& ok) {
        std::vector<double> v{5, 1, 4, 2, 3};
        CHECK(std::fabs(percentile(v, 50) - 3) < 1e-12);
        v = {1, 2, 3, 4};
        CHECK(std::fabs(percentile(v, 99.9) - 3.997) < 1e-12);
        v = {10, 0};
        CHECK(std::fabs(percentile(v, 25) - 2.5) < 1e-12);
    });

    test("rotation is clockwise", [](bool& ok) {
        Image a(2, 3, 1, 8);
        for (int i = 0; i < 6; i++) a.px[size_t(i)] = uint16_t(i);  // rows: 0 1 2 / 3 4 5
        Image r = rotate_cw(a, 90);                           // rows: 3 0 / 4 1 / 5 2
        CHECK(r.h == 3 && r.w == 2 && r.at(0, 0, 0) == 3 && r.at(0, 1, 0) == 0 && r.at(2, 1, 0) == 2);
        Image back = rotate_cw(rotate_cw(rotate_cw(r, 90), 90), 90);
        CHECK(back.px == a.px);
    });

    test("C interface (as the app uses it): check, preview, scan, cancel", [](bool& ok) {
        cs_connection c{1, 1, 1.6, 0, 0};  // simulated, 1 frame, brightness 1.6, no strip, no slide feed
        cs_status st;
        CHECK(cs_check(&c, &st) == CS_OK);
        CHECK(std::string(st.adapter_name) == "Mount" && st.film_loaded == 1 && st.max_dpi == 2900);
        std::string out = tmp("capi.tif");
        cs_scan_request r{};
        r.dpi = 725;
        r.infrared = 1;
        r.film = -1;
        r.autofocus = -1;
        r.proof = 1;
        r.dust = 1;
        r.color = 1;
        r.keep_raw = 1;
        r.out_path = out.c_str();
        cs_scan_result res;
        int calls = 0;
        auto count = [](void* ctx, const char*, double) { ++*static_cast<int*>(ctx); return 1; };
        CHECK(cs_scan(&c, &r, count, &calls, &res) == CS_OK);
        CHECK(calls > 2 && res.width == 725 && res.height == 1062);
        CHECK(std::string(res.show_path) == path_stem(out) + "_final_proof.png");
        CHECK(std::string(res.files).find("_ir.tif") != std::string::npos);
        CHECK(std::string(res.film) == "positive");
        TiffMeta fm;
        Image fin = read_tiff(path_stem(out) + "_final.tif", &fm);
        CHECK(fin.c == 3 && fin.bits == 16 && !fm.icc.empty());
        CHECK(fm.description.find("infrared dust removal; colour correction") != std::string::npos);
        // and again offline, as "Process a Saved Scan" does
        cs_process_request pr{out.c_str(), 1, 1, -1, 0};
        CHECK(cs_process(&pr, nullptr, nullptr, &res) == CS_OK);
        auto stop = [](void*, const char*, double) { return 0; };
        CHECK(cs_scan(&c, &r, stop, nullptr, &res) == CS_CANCELLED);
        cs_scan_request p{};
        p.preview = 1;
        p.film = -1;
        p.autofocus = -1;
        p.rotate = 45;
        std::string png = tmp("capi.png");
        p.out_path = png.c_str();
        CHECK(cs_scan(&c, &p, nullptr, nullptr, &res) == CS_ERROR && std::string(res.error).find("rotation") != std::string::npos);
        for (const char* suffix : {".tif", "_ir.tif", "_proof.png", "_final.tif", "_final_proof.png"})
            std::remove((path_stem(out) + suffix).c_str());
    });

    test("batch scanning: media checks, the slide feed and slides only", [](bool& ok) {
        cs_connection c{1, 1, 1.6, 0, 1};  // simulated, slides come and go
        cs_media m;
        CHECK(cs_media_check(&c, &m) == CS_OK && std::string(m.adapter_name) == "Mount" && m.film_loaded == 1);
        std::string out = tmp("batch.tif");
        cs_scan_request r{};
        r.dpi = 290;
        r.film = -1;
        r.autofocus = 0;
        r.slides_only = 1;
        r.out_path = out.c_str();
        cs_scan_result res;
        CHECK(cs_scan(&c, &r, nullptr, nullptr, &res) == CS_OK);
        std::string seen;  // the slide stays for 2 checks, is out for 3, then the next one is in
        for (int i = 0; i < 6; i++) {
            CHECK(cs_media_check(&c, &m) == CS_OK);
            seen += m.film_loaded ? "1" : "0";
        }
        CHECK(seen == "110001");
        CHECK(cs_scan(&c, &r, nullptr, nullptr, &res) == CS_OK);  // the next slide
        std::remove(out.c_str());
        // never with the strip adapter, and the media check says which adapter it is
        cs_connection strip{1, 1, 1.6, 1, 0};
        CHECK(cs_media_check(&strip, &m) == CS_OK && std::string(m.adapter_name) == "6Strip");
        CHECK(cs_scan(&strip, &r, nullptr, nullptr, &res) == CS_ERROR);
        CHECK(std::string(res.error).find("MA-20") != std::string::npos);
        // without the slide feed the simulated slide is always in
        cs_connection plain{1, 1, 1.6, 0, 0};
        CHECK(cs_media_check(&plain, &m) == CS_OK && m.film_loaded == 1);
    });


    test("finished picture only (the app's default): one file, which process refuses", [](bool& ok) {
        cs_connection c{1, 1, 1.6, 0, 0};
        std::string out = tmp("finished.tif");
        cs_scan_request r{};
        r.dpi = 725;
        r.film = -1;
        r.autofocus = -1;
        r.dust = 1;
        r.color = 1;
        r.out_path = out.c_str();  // keep_raw 0, proof 0
        cs_scan_result res;
        CHECK(cs_scan(&c, &r, nullptr, nullptr, &res) == CS_OK);
        CHECK(std::string(res.files) == out + "\n");
        CHECK(std::string(res.show_path) == out);
        for (const char* other : {"_ir.tif", "_final.tif", "_proof.png", "_final_proof.png"})
            CHECK(!cs::file_exists(cs::path_stem(out) + other));
        cs::TiffMeta fm;
        cs::Image fin = cs::read_tiff(out, &fm);
        CHECK(fin.c == 3 && !fm.icc.empty());
        CHECK(fm.description.find("infrared dust removal; colour correction") != std::string::npos);
        cs_process_request pr{out.c_str(), 1, 1, -1, 0};
        CHECK(cs_process(&pr, nullptr, nullptr, &res) == CS_ERROR);
        CHECK(std::string(res.error).find("already a finished picture") != std::string::npos);
        CHECK(!cs::file_exists(cs::path_stem(out) + "_final.tif"));
        std::remove(out.c_str());
    });

    test("strip (SA-21): survey, plan and joined pictures match the simulated film", [](bool& ok) {
        using namespace cs;
        StripModel m;  // 4 pictures of 4060 units, each but the first straddling two windows
        cs_connection c{1, 6, 1.6, 1, 0};
        cs_status st;
        CHECK(cs_check(&c, &st) == CS_OK && std::string(st.adapter_name) == "6Strip" && st.is_strip_adapter);
        // Preview: the survey of the whole strip
        std::string pv = tmp("strip-preview.png");
        cs_scan_request r{};
        r.preview = 1;
        r.film = 0;
        r.autofocus = -1;
        r.strip_preview = 1;
        r.out_path = pv.c_str();
        cs_scan_result res;
        CHECK(cs_scan(&c, &r, nullptr, nullptr, &res) == CS_OK);
        CHECK(std::string(res.show_path) == tmp("strip-preview_survey.png"));
        CHECK(std::string(res.files) == tmp("strip-preview_survey.png") + "\n");
        // Scan picture 3 (windows 3 and 4) at 580 dpi: its height is the picture plus the margins
        std::string out = tmp("strip.tif");
        r = cs_scan_request{};
        r.dpi = 580;
        r.film = -1;
        r.autofocus = -1;
        r.pictures = "3";
        r.out_path = out.c_str();
        CHECK(cs_scan(&c, &r, nullptr, nullptr, &res) == CS_OK);
        std::string files = res.files;
        CHECK(files.find("strip_3.tif") != std::string::npos && files.find("strip_1.tif") == std::string::npos);
        CHECK(std::string(res.film) == "colour");
        Image pic = read_tiff(path_stem(out) + "_3.tif");
        int pitch = 5, margin = int(std::nearbyint(0.5 / (25.4 / 2900)));
        int expect = (m.picture + 2 * margin) / pitch;
        CHECK(std::abs(pic.h - expect) <= 2 && pic.w >= 575);
        if (std::abs(pic.h - expect) > 2) std::printf("    picture 3: %d rows, expected %d\n", pic.h, expect);
    });

    test("random numbers match numpy's default_rng", [](bool& ok) {
        // numpy: np.random.default_rng(0).random(5); the 128-bit arithmetic is written
        // out by hand (MSVC has no __uint128_t), so this pins it on every compiler.
        NumpyRandom r(0);
        const double want[5] = {0.63696169, 0.26978671, 0.04097352, 0.01652764, 0.81327024};
        for (double w : want) {
            double got = r.next_double();
            CHECK(std::fabs(got - w) < 1e-8);
            if (std::fabs(got - w) >= 1e-8) std::printf("    got %.17g, numpy %.8f\n", got, w);
        }
    });

    test("compressor: CRC-32 and zlib streams for PNG", [](bool& ok) {
        using namespace cs;
        const uint8_t iend[4] = {'I', 'E', 'N', 'D'};
        CHECK(crc32(iend, 4) == 0xAE426082u);  // every PNG's IEND chunk
        const char* abc = "123456789";
        CHECK(crc32(reinterpret_cast<const uint8_t*>(abc), 9) == 0xCBF43926u);  // the standard check value
        // only the zlib header is checked here; tests/test_native.py decodes the CLI's PNGs
        // with an outside decoder (Pillow)
        std::vector<std::vector<uint8_t>> inputs = {{}, {42}, std::vector<uint8_t>(100000, 7)};
        std::vector<uint8_t> mixed;
        uint32_t x = 1;
        for (int i = 0; i < 300000; i++) {
            x = x * 1103515245u + 12345u;
            mixed.push_back(i % 3 ? uint8_t(x >> 24) : uint8_t((i / 7) & 0xff));
        }
        inputs.push_back(mixed);
        for (auto& in : inputs) {
            auto z = zlib_compress(in.data(), in.size());
            CHECK(z.size() >= 6 && z[0] == 0x78 && ((z[0] << 8) | z[1]) % 31 == 0);
        }
        CHECK(zlib_compress(inputs[2].data(), inputs[2].size()).size() < 1000);  // long runs shrink
    });

    std::printf("\n%d of %d tests passed\n", g_run - g_failed, g_run);
    return g_failed ? 1 : 0;
}
