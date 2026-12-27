// SPDX-License-Identifier: GPL-2.0-only
// Linux USB transport through usbfs (/dev/bus/usb), the kernel interface libusb itself
// uses. No kernel driver and no libusb needed; only permission to open the device node,
// which a udev rule gives (SANE's, or native/linux/60-frameforty.rules).
#include "transport.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>

namespace cs {

namespace {

const char* SYSFS_USB = "/sys/bus/usb/devices";

// The kernel copies each transfer through one contiguous buffer, so large ones are split
// (into the size libusb uses). A multiple of every bulk packet size.
constexpr size_t MAX_TRANSFER = 16384;

std::string errno_text(int e) { return strf("%s (errno %d)", std::strerror(e), e); }

// A sysfs attribute, without its newline; "" if it can't be read.
std::string attribute(const std::string& dir, const char* name) {
    int fd = ::open((dir + "/" + name).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return "";
    char buf[256];
    ssize_t n = ::read(fd, buf, sizeof buf);
    ::close(fd);
    std::string s(buf, n > 0 ? size_t(n) : 0);
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}

struct Found {
    uint16_t pid = 0;
    int bus = 0, dev = 0, config = 0;  // config 0: none is active
    std::string node() const { return strf("/dev/bus/usb/%03d/%03d", bus, dev); }
};

std::vector<Found> coolscans() {
    std::vector<Found> out;
    DIR* d = ::opendir(SYSFS_USB);
    if (!d) {
        if (errno == ENOENT) return out;  // no USB on this computer
        throw TransportError("Could not list USB devices: " + errno_text(errno));
    }
    while (dirent* e = ::readdir(d)) {
        if (e->d_name[0] == '.' || std::strchr(e->d_name, ':')) continue;  // "1-2:1.0" is an interface
        std::string dir = std::string(SYSFS_USB) + "/" + e->d_name;
        if (std::strtol(attribute(dir, "idVendor").c_str(), nullptr, 16) != NIKON_VID) continue;
        Found f;
        f.pid = uint16_t(std::strtol(attribute(dir, "idProduct").c_str(), nullptr, 16));
        if (!product_name(f.pid)) continue;
        f.bus = std::atoi(attribute(dir, "busnum").c_str());
        f.dev = std::atoi(attribute(dir, "devnum").c_str());
        f.config = std::atoi(attribute(dir, "bConfigurationValue").c_str());
        out.push_back(f);
    }
    ::closedir(d);
    std::sort(out.begin(), out.end(),
              [](const Found& a, const Found& b) { return a.bus != b.bus ? a.bus < b.bus : a.dev < b.dev; });
    return out;
}

class LinuxUsbTransport : public Transport {
public:
    LinuxUsbTransport(const Found& f, int timeout_ms, bool trace) : timeout_(unsigned(timeout_ms)), trace_(trace) {
        std::string node = f.node();
        fd_ = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
        if (fd_ < 0) {
            int e = errno;
            if (e == EACCES || e == EPERM)
                throw TransportError(strf("Found the %s, but you don't have permission to use it (%s). Install "
                                          "FrameForty's udev rule: copy 60-frameforty.rules to /etc/udev/rules.d, then "
                                          "unplug the scanner and plug it back in.",
                                          product_name(f.pid), node.c_str()));
            throw TransportError(strf("Could not open the scanner (%s): %s", node.c_str(), errno_text(e).c_str()));
        }
        try {
            setup(f.config);
        } catch (...) {
            close();  // the destructor doesn't run when a constructor throws
            throw;
        }
    }

    ~LinuxUsbTransport() override { close(); }

    void write(const Bytes& data) override {
        if (trace_) logf(Level::Debug, "OUT %4zu: %s", data.size(), hex(data).c_str());
        for (size_t done = 0; done < data.size();) {
            size_t want = std::min(data.size() - done, MAX_TRANSFER);
            int n = bulk(out_, const_cast<uint8_t*>(data.data()) + done, want);
            if (n < 0) {
                int e = errno;
                recover(out_);
                throw TransportError("USB write failed: " + errno_text(e));
            }
            if (size_t(n) != want)
                throw TransportError(strf("Short USB write: %zu of %zu bytes", done + size_t(n), data.size()));
            done += want;
        }
    }

    Bytes read(size_t size) override {
        Bytes buf(size);
        size_t got = 0;
        double t0 = now_s();
        while (got < size) {
            size_t want = std::min(size - got, MAX_TRANSFER);
            int n = bulk(in_, buf.data() + got, want);
            if (n < 0) {
                int e = errno;
                recover(in_);
                throw TransportError(strf("USB read of %zu bytes failed: %s", size, errno_text(e).c_str()));
            }
            got += size_t(n);
            if (size_t(n) < want) break;  // a short packet ends the read, as on macOS and Windows
        }
        buf.resize(got);
        if (trace_)
            logf(Level::Debug, "IN  %4zu/%zu (%.0f ms): %s", got, size, (now_s() - t0) * 1000, hex(buf).c_str());
        return buf;
    }

    void close() override {
        if (fd_ < 0) return;
        if (claimed_) ::ioctl(fd_, USBDEVFS_RELEASEINTERFACE, &intf_);
        ::close(fd_);
        fd_ = -1;
        claimed_ = false;
    }

private:
    void setup(int config) {
        Bytes desc = descriptors();
        if (config == 0) {  // like sanei_usb: make sure a configuration is active
            if (desc.size() < 18 + 9) throw TransportError("Could not read the scanner's USB descriptors.");
            int value = desc[18 + 5];  // the first configuration's bConfigurationValue
            if (::ioctl(fd_, USBDEVFS_SETCONFIGURATION, &value) < 0)
                throw TransportError("Could not configure the scanner's USB device: " + errno_text(errno));
            config = value;
        }
        find_endpoints(desc, config);
        claim();
        logf(Level::Debug, "Endpoints: OUT 0x%02x, IN 0x%02x (max packet %d)", out_, in_, mps_);
    }

    // The device descriptor, then every configuration with its interfaces and endpoints:
    // what reading a usbfs device node gives.
    Bytes descriptors() {
        Bytes all;
        uint8_t buf[1024];
        ssize_t n;
        while ((n = ::read(fd_, buf, sizeof buf)) > 0) all.insert(all.end(), buf, buf + n);
        return all;
    }

    // The first bulk OUT and IN of the active configuration's first interface.
    void find_endpoints(const Bytes& d, int config) {
        bool in_config = false, in_intf = false, have_intf = false;
        for (size_t i = 0; i + 2 <= d.size() && d[i] >= 2 && i + d[i] <= d.size(); i += d[i]) {
            // Descriptor types: 2 configuration, 4 interface, 5 endpoint (bulk: attributes 2).
            int len = d[i], type = d[i + 1];
            if (type == 2 && len >= 9) {
                in_config = d[i + 5] == config;
                in_intf = false;
            } else if (type == 4 && len >= 9) {
                in_intf = in_config && !have_intf;
                if (in_intf) {
                    intf_ = d[i + 2];
                    have_intf = true;
                }
            } else if (type == 5 && len >= 7 && in_intf && (d[i + 3] & 0x03) == 0x02) {
                if (d[i + 2] & 0x80) {
                    if (!in_) {
                        in_ = d[i + 2];
                        mps_ = d[i + 4] | (d[i + 5] & 0x07) << 8;
                    }
                } else if (!out_) {
                    out_ = d[i + 2];
                }
            }
        }
        if (!in_ || !out_) throw TransportError("Scanner has no bulk IN/OUT endpoints; unexpected device.");
    }

    void claim() {
        int r = ::ioctl(fd_, USBDEVFS_CLAIMINTERFACE, &intf_);
        if (r < 0 && errno == EBUSY) {
            // Held by a kernel driver: take it over. Held by another program (which shows
            // as the driver "usbfs"): leave it alone, and this fails with EBUSY again.
            usbdevfs_disconnect_claim dc{};
            dc.interface = unsigned(intf_);
            dc.flags = USBDEVFS_DISCONNECT_CLAIM_EXCEPT_DRIVER;
            std::strcpy(dc.driver, "usbfs");
            r = ::ioctl(fd_, USBDEVFS_DISCONNECT_CLAIM, &dc);
        }
        if (r < 0)
            throw TransportError(strf("Could not claim the scanner's USB interface: %s. Another program (VueScan, "
                                      "SANE, the Python app) may be using it.", errno_text(errno).c_str()));
        claimed_ = true;
    }

    int bulk(unsigned ep, uint8_t* data, size_t n) {
        usbdevfs_bulktransfer t{};
        t.ep = ep;
        t.len = unsigned(n);
        t.timeout = timeout_;
        t.data = data;
        return ::ioctl(fd_, USBDEVFS_BULK, &t);
    }

    void recover(unsigned ep) {
        // After a timeout or stall the pipe must be cleared before it can be used again.
        ::ioctl(fd_, USBDEVFS_CLEAR_HALT, &ep);
    }

    int fd_ = -1;
    int intf_ = 0;
    bool claimed_ = false;
    unsigned in_ = 0, out_ = 0;
    int mps_ = 0;
    unsigned timeout_;
    bool trace_;
};

}  // namespace

std::vector<UsbDevice> find_devices() {
    std::vector<UsbDevice> out;
    for (auto& f : coolscans()) {
        std::string where = strf("bus %03d device %03d", f.bus, f.dev);
        if (::access(f.node().c_str(), R_OK | W_OK) != 0) where += "; no permission: needs the udev rule";
        out.push_back({f.pid, product_name(f.pid), where});
    }
    return out;
}

std::unique_ptr<Transport> open_usb(int timeout_ms, bool trace, bool quiet) {
    auto found = coolscans();
    if (found.empty())
        throw DeviceNotFound("No Nikon Coolscan found on USB (looking for 04b0:4000/4001/4002). "
                             "Check the cable and power. After power-on the scanner can take a while to appear.");
    auto t = std::make_unique<LinuxUsbTransport>(found[0], timeout_ms, trace);
    if (!quiet) logf(Level::Info, "Using %s", product_name(found[0].pid));
    return t;
}

}  // namespace cs
