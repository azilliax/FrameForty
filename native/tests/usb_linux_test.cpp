// SPDX-License-Identifier: GPL-2.0-only
// The Linux USB transport without a scanner: this program supplies its own open, read,
// opendir and ioctl, which show usb_linux.cpp a made-up /sys and /dev/bus/usb with an
// LS-40 on it, and pass its bulk transfers to the simulated LS-40. Run with `make test`.
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <utility>

#include "../engine/jobs.hpp"
#include "../engine/simulator.hpp"

using namespace cs;
namespace fs = std::filesystem;

namespace {

// The made-up device and what the USB code did to it.
struct Fake {
    std::string root;           // holds sys/ and node
    int fd = -1;                // the open device node
    std::unique_ptr<SimulatedScanner> scanner;
    SimOptions options;
    int open_errno = 0;         // fail opening the node with this
    int bulk_errno = 0;         // fail the next bulk transfer with this
    std::string holder;         // who has the interface: "", "usbfs" or a kernel driver
    int claims = 0, releases = 0, takeovers = 0, halts = 0, configured = 0;
    size_t largest = 0;         // the largest bulk transfer asked for (bytes)
} fake;

// The C library's own function, which the ones below stand in for.
template <class F>
F real(const char* name) { return reinterpret_cast<F>(::dlsym(RTLD_NEXT, name)); }

const std::string SYS = "/sys/bus/usb/devices", NODE = "/dev/bus/usb/003/007";

int fake_ioctl(unsigned long req, void* arg) {
    auto fail = [](int e) { errno = e; return -1; };
    switch (req) {
    case USBDEVFS_CLAIMINTERFACE:
        if (!fake.holder.empty()) return fail(EBUSY);
        fake.claims++;
        return 0;
    case USBDEVFS_DISCONNECT_CLAIM: {
        auto* d = static_cast<usbdevfs_disconnect_claim*>(arg);
        if ((d->flags & USBDEVFS_DISCONNECT_CLAIM_EXCEPT_DRIVER) && fake.holder == d->driver) return fail(EBUSY);
        fake.takeovers++;
        fake.claims++;
        return 0;
    }
    case USBDEVFS_RELEASEINTERFACE: fake.releases++; return 0;
    case USBDEVFS_SETCONFIGURATION: fake.configured = *static_cast<int*>(arg); return 0;
    case USBDEVFS_CLEAR_HALT: fake.halts++; return 0;
    case USBDEVFS_BULK: {
        auto* t = static_cast<usbdevfs_bulktransfer*>(arg);
        if (fake.bulk_errno) return fail(std::exchange(fake.bulk_errno, 0));
        fake.largest = std::max(fake.largest, size_t(t->len));
        auto* p = static_cast<uint8_t*>(t->data);
        try {
            if (t->ep == 0x01) {
                // A data-out phase may arrive in several transfers; the simulator wants it whole.
                static Bytes held;
                held.insert(held.end(), p, p + t->len);
                if (t->len == 16384) return int(t->len);  // a full 16 KiB piece: more follows
                fake.scanner->write(held);
                held.clear();
                return int(t->len);
            }
            if (t->ep != 0x82) return fail(ENOENT);
            Bytes r = fake.scanner->read(t->len);
            std::memcpy(p, r.data(), r.size());
            return int(r.size());
        } catch (const std::exception& e) {
            std::printf("    simulator: %s\n", e.what());
            return fail(EPROTO);
        }
    }
    default: return fail(ENOTTY);
    }
}

}  // namespace

extern "C" {

int open(const char* path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    int mode = (flags & O_CREAT) ? va_arg(ap, int) : 0;
    va_end(ap);
    auto f = real<int (*)(const char*, int, ...)>("open");
    std::string p = path;
    if (p == NODE) {
        if (fake.open_errno) { errno = fake.open_errno; return -1; }
        fake.scanner = std::make_unique<SimulatedScanner>(fake.options);
        return fake.fd = f((fake.root + "/node").c_str(), O_RDONLY | O_CLOEXEC);
    }
    if (p.compare(0, SYS.size(), SYS) == 0) p = fake.root + "/sys" + p.substr(SYS.size());
    return f(p.c_str(), flags, mode);
}

DIR* opendir(const char* path) {
    std::string p = path == SYS ? fake.root + "/sys" : path;
    return real<DIR* (*)(const char*)>("opendir")(p.c_str());
}

int ioctl(int fd, unsigned long req, ...) noexcept {
    va_list ap;
    va_start(ap, req);
    void* arg = va_arg(ap, void*);
    va_end(ap);
    if (fd == fake.fd && fd >= 0) return fake_ioctl(req, arg);
    return real<int (*)(int, unsigned long, ...)>("ioctl")(fd, req, arg);
}

}  // extern "C"

namespace {

int failed = 0, count = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    count++;
    failed += !ok;
}

// A USB device in the made-up /sys (cfg "": not configured).
void device(const char* name, const char* vid, const char* pid, const char* bus, const char* dev, const char* cfg) {
    fs::path d = fs::path(fake.root) / "sys" / name;
    fs::create_directories(d);
    for (auto& [k, v] : {std::pair{"idVendor", vid}, {"idProduct", pid}, {"busnum", bus}, {"devnum", dev},
                         {"bConfigurationValue", cfg}})
        std::ofstream(d / k) << v << "\n";
}

std::string error_of(const std::function<void()>& f) {
    try {
        f();
    } catch (const std::exception& e) {
        return e.what();
    }
    return "";
}

std::string contents(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

}  // namespace

int main() {
    set_log_level(Level::Error);
    char dir[] = "/tmp/frameforty-usb-test-XXXXXX";
    if (!::mkdtemp(dir)) return 1;
    fake.root = dir;
    device("usb3", "1d6b", "0002", "3", "1", "1");
    device("3-1", "04b0", "0428", "3", "4", "1");  // a Nikon camera
    check(find_devices().empty() && !error_of([] { open_usb(); }).empty(), "a Nikon camera isn't taken for a scanner");

    device("3-2", "04b0", "4000", "3", "7", "1");
    fs::create_directories(fs::path(dir) / "sys" / "3-2:1.0");
    // Device, then configuration 1 with one interface: interrupt IN 0x83, bulk OUT 0x01, bulk IN 0x82.
    const unsigned char desc[] = {
        18, 1, 0x10, 0x01, 0, 0, 0, 8, 0xB0, 0x04, 0x00, 0x40, 0, 1, 1, 2, 0, 1,
        9, 2, 39, 0, 1, 1, 0, 0xC0, 0,
        9, 4, 0, 0, 3, 0xFF, 0, 0, 0,
        7, 5, 0x83, 3, 8, 0, 10, 7, 5, 0x01, 2, 64, 0, 0, 7, 5, 0x82, 2, 64, 0, 0};
    std::ofstream(fs::path(dir) / "node", std::ios::binary).write(reinterpret_cast<const char*>(desc), sizeof desc);
    auto devs = find_devices();
    check(devs.size() == 1 && devs[0].pid == 0x4000 && devs[0].location.find("bus 003 device 007") == 0,
          "the LS-40 is found, with its bus and device number");

    // The same scan straight from the simulator and through the USB code: identical files.
    // `burst` is how the real firmware sends image data.
    fake.options.burst = 4094;
    ScanJob j;
    j.dpi = 725;
    j.infrared = true;
    OpenOptions direct, usb;
    direct.simulate = true;
    direct.sim = fake.options;
    j.out = std::string(dir) + "/direct.tif";
    run_scan(direct, j);
    j.out = std::string(dir) + "/usb.tif";
    run_scan(usb, j);
    std::string a = contents(std::string(dir) + "/direct.tif"), b = contents(std::string(dir) + "/usb.tif");
    check(a.size() > 100000 && a == b, "a scan over usbfs is identical to the simulator's own");
    check(contents(std::string(dir) + "/direct_ir.tif") == contents(std::string(dir) + "/usb_ir.tif"), "... infrared too");
    fake.options.burst.reset();
    j.out = std::string(dir) + "/whole.tif";
    run_scan(usb, j);
    check(contents(std::string(dir) + "/whole.tif") == a, "... and without short packets (reads split and joined)");
    check(fake.largest == 16384, "no transfer is larger than 16 KiB");
    check(fake.claims == 2 && fake.releases == 2 && fake.takeovers == 0, "the interface is claimed and released");

    fake.bulk_errno = ETIMEDOUT;
    auto t = open_usb();
    std::string e = error_of([&] { t->read(8); });
    check(e.find("timed out") != std::string::npos && fake.halts == 1, "a timeout is reported and the pipe cleared");
    t.reset();

    fake.holder = "usbfs";
    e = error_of([] { open_usb(); });
    check(e.find("Another program") != std::string::npos && fake.takeovers == 0, "a scanner in use by a program is left alone");
    fake.holder = "somedriver";
    check(error_of([] { open_usb(); }).empty() && fake.takeovers == 1, "a kernel driver is taken off");
    fake.holder.clear();

    fake.open_errno = EACCES;
    e = error_of([] { open_usb(); });
    check(e.find("60-frameforty.rules") != std::string::npos, "no permission: the message names the udev rule");
    fake.open_errno = 0;

    device("3-2", "04b0", "4000", "3", "7", "");
    check(error_of([] { open_usb(); }).empty() && fake.configured == 1, "an unconfigured scanner is configured");

    fs::remove_all(dir);
    std::printf("\n%d of %d USB tests passed\n", count - failed, count);
    return failed ? 1 : 0;
}
