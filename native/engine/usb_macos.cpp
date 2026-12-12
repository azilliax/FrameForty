// SPDX-License-Identifier: GPL-2.0-only
// macOS USB transport through IOKit's user-space USB interfaces (IOUSBLib), the same
// interfaces libusb uses on macOS. No kernel driver and no libusb needed.
#include "transport.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <mach/mach.h>

namespace cs {

const char* product_name(uint16_t pid) {
    switch (pid) {
        case 0x4000: return "LS-40 ED (Coolscan IV ED)";
        case 0x4001: return "LS-50 ED (Coolscan V ED)";
        case 0x4002: return "LS-5000 ED (Super Coolscan 5000 ED)";
        default: return nullptr;
    }
}

namespace {

using DevIf = IOUSBDeviceInterface650;
using IntfIf = IOUSBInterfaceInterface800;
#define DEV_IID kIOUSBDeviceInterfaceID650
#define INTF_IID kIOUSBInterfaceInterfaceID800

std::string kr_text(IOReturn kr) { return strf("%s (0x%08x)", mach_error_string(kr), kr); }

int number_property(io_service_t s, const char* key) {
    CFStringRef k = CFStringCreateWithCString(nullptr, key, kCFStringEncodingASCII);
    CFTypeRef v = IORegistryEntryCreateCFProperty(s, k, kCFAllocatorDefault, 0);
    CFRelease(k);
    int out = -1;
    if (v) {
        if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &out);
        CFRelease(v);
    }
    return out;
}

// Every USB device service with Nikon's vendor id and a Coolscan product id.
std::vector<std::pair<io_service_t, uint16_t>> coolscan_services() {
    std::vector<std::pair<io_service_t, uint16_t>> out;
    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBHostDeviceClassName);
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &it) != KERN_SUCCESS)
        throw TransportError("Could not list USB devices (IOKit).");
    while (io_service_t s = IOIteratorNext(it)) {
        int vid = number_property(s, "idVendor"), pid = number_property(s, "idProduct");
        if (vid == NIKON_VID && product_name(uint16_t(pid))) {
            out.emplace_back(s, uint16_t(pid));
        } else {
            IOObjectRelease(s);
        }
    }
    IOObjectRelease(it);
    return out;
}

template <class T>
T** query(io_service_t s, CFUUIDRef client_type, CFUUIDRef iid, const char* what) {
    IOCFPlugInInterface** plugin = nullptr;
    SInt32 score = 0;
    IOReturn kr = IOCreatePlugInInterfaceForService(s, client_type, kIOCFPlugInInterfaceID, &plugin, &score);
    if (kr != kIOReturnSuccess || !plugin)
        throw TransportError(strf("Could not open the scanner's %s: %s", what, kr_text(kr).c_str()));
    T** obj = nullptr;
    HRESULT hr = (*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(iid), (LPVOID*)&obj);
    IODestroyPlugInInterface(plugin);
    if (hr || !obj) throw TransportError(strf("Could not open the scanner's %s (no interface)", what));
    return obj;
}

class MacUsbTransport : public Transport {
public:
    MacUsbTransport(io_service_t service, uint16_t pid, int timeout_ms, bool trace)
        : timeout_(UInt32(timeout_ms)), trace_(trace) {
        dev_ = query<DevIf>(service, kIOUSBDeviceUserClientTypeID, DEV_IID, "USB device");
        // Like sanei_usb: make sure a configuration is active. Opening the device can fail
        // when the system already holds it; the interface may still be usable then.
        IOReturn kr = (*dev_)->USBDeviceOpen(dev_);
        dev_open_ = kr == kIOReturnSuccess;
        UInt8 cfg = 0;
        (*dev_)->GetConfiguration(dev_, &cfg);
        if (cfg == 0) {
            if (!dev_open_) throw TransportError("The scanner is in use by another program (USB device busy).");
            IOUSBConfigurationDescriptorPtr desc = nullptr;
            if ((*dev_)->GetConfigurationDescriptorPtr(dev_, 0, &desc) == kIOReturnSuccess && desc)
                (*dev_)->SetConfiguration(dev_, desc->bConfigurationValue);
        }
        IOUSBFindInterfaceRequest req{kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare,
                                      kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare};
        io_iterator_t it = 0;
        kr = (*dev_)->CreateInterfaceIterator(dev_, &req, &it);
        io_service_t isvc = kr == kIOReturnSuccess ? IOIteratorNext(it) : 0;
        if (it) IOObjectRelease(it);
        if (!isvc) throw TransportError("The scanner has no USB interface; unexpected device.");
        intf_ = query<IntfIf>(isvc, kIOUSBInterfaceUserClientTypeID, INTF_IID, "USB interface");
        IOObjectRelease(isvc);
        kr = (*intf_)->USBInterfaceOpen(intf_);
        if (kr != kIOReturnSuccess)
            throw TransportError(strf("Could not claim the scanner's USB interface (%s). Another program "
                                      "(VueScan, Nikon Scan, SANE, the Python app) may be using it.",
                                      kr_text(kr).c_str()));
        intf_open_ = true;
        UInt8 n = 0;
        (*intf_)->GetNumEndpoints(intf_, &n);
        for (UInt8 ref = 1; ref <= n; ref++) {
            UInt8 dir, num, type, interval;
            UInt16 mps;
            if ((*intf_)->GetPipeProperties(intf_, ref, &dir, &num, &type, &mps, &interval) != kIOReturnSuccess)
                continue;
            if (type != kUSBBulk) continue;
            if (dir == kUSBOut && !out_) out_ = ref;
            if (dir == kUSBIn && !in_) { in_ = ref; mps_ = mps; }
        }
        if (!out_ || !in_) throw TransportError("Scanner has no bulk IN/OUT endpoints; unexpected device.");
        logf(Level::Info, "Using %s", product_name(pid));
        logf(Level::Debug, "Pipes: OUT %d, IN %d (max packet %d)", out_, in_, mps_);
    }

    ~MacUsbTransport() override { close(); }

    void write(const Bytes& data) override {
        if (trace_) logf(Level::Debug, "OUT %4zu: %s", data.size(), hex(data).c_str());
        IOReturn kr = (*intf_)->WritePipeTO(intf_, out_, (void*)data.data(), UInt32(data.size()), timeout_, timeout_);
        if (kr != kIOReturnSuccess) {
            recover(out_);
            throw TransportError("USB write failed: " + kr_text(kr));
        }
    }

    Bytes read(size_t size) override {
        Bytes buf(size);
        UInt32 n = UInt32(size);
        double t0 = now_s();
        IOReturn kr = (*intf_)->ReadPipeTO(intf_, in_, buf.data(), &n, timeout_, timeout_);
        if (kr != kIOReturnSuccess) {
            recover(in_);
            throw TransportError(strf("USB read of %zu bytes failed: %s", size, kr_text(kr).c_str()));
        }
        buf.resize(n);
        if (trace_)
            logf(Level::Debug, "IN  %4u/%zu (%.0f ms): %s", n, size, (now_s() - t0) * 1000, hex(buf).c_str());
        return buf;
    }

    void close() override {
        if (intf_) {
            if (intf_open_) (*intf_)->USBInterfaceClose(intf_);
            (*intf_)->Release(intf_);
            intf_ = nullptr;
        }
        if (dev_) {
            if (dev_open_) (*dev_)->USBDeviceClose(dev_);
            (*dev_)->Release(dev_);
            dev_ = nullptr;
        }
    }

private:
    void recover(UInt8 pipe) {
        // After a timeout or stall the pipe must be cleared before it can be used again.
        (*intf_)->AbortPipe(intf_, pipe);
        (*intf_)->ClearPipeStallBothEnds(intf_, pipe);
    }

    DevIf** dev_ = nullptr;
    IntfIf** intf_ = nullptr;
    bool dev_open_ = false, intf_open_ = false;
    UInt8 out_ = 0, in_ = 0;
    UInt16 mps_ = 0;
    UInt32 timeout_;
    bool trace_;
};

}  // namespace

std::vector<UsbDevice> find_devices() {
    std::vector<UsbDevice> out;
    for (auto& [s, pid] : coolscan_services()) {
        int loc = number_property(s, "locationID");
        out.push_back({pid, product_name(pid), strf("location 0x%08x", loc)});
        IOObjectRelease(s);
    }
    return out;
}

std::unique_ptr<Transport> open_usb(int timeout_ms, bool trace) {
    auto svcs = coolscan_services();
    if (svcs.empty())
        throw TransportError("No Nikon Coolscan found on USB (looking for 04b0:4000/4001/4002). "
                             "Check the cable and power. After power-on the scanner can take a while to appear.");
    std::unique_ptr<Transport> t;
    try {
        t = std::make_unique<MacUsbTransport>(svcs[0].first, svcs[0].second, timeout_ms, trace);
    } catch (...) {
        for (auto& s : svcs) IOObjectRelease(s.first);
        throw;
    }
    for (auto& s : svcs) IOObjectRelease(s.first);
    return t;
}

}  // namespace cs
