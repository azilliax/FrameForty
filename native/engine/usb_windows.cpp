// SPDX-License-Identifier: GPL-2.0-only
// Windows USB transport through WinUSB (winusb.dll, part of Windows 10 and 11). The
// scanner needs Windows' own WinUSB driver attached to it ("WinUsb Device" in Device
// Manager): no Nikon driver, no libusb, no download.
#include "transport.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// (windows.h first)
#include <cfgmgr32.h>
#include <setupapi.h>
#include <winusb.h>

#include <algorithm>
#include <cwctype>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "winusb.lib")
#pragma comment(lib, "cfgmgr32.lib")

namespace cs {

namespace {

// GUID_DEVINTERFACE_USB_DEVICE: the interface every USB device exposes; WinUSB opens it.
const GUID USB_DEVICE_GUID = {0xA5DCBF10, 0x6530, 0x11D2, {0x90, 0x1F, 0x00, 0xC0, 0x4F, 0xB9, 0x51, 0xED}};

std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

std::string win_error(DWORD e) {
    wchar_t* msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                   e, 0, reinterpret_cast<wchar_t*>(&msg), 0, nullptr);
    std::wstring w = msg ? msg : L"";
    if (msg) LocalFree(msg);
    while (!w.empty() && (w.back() == L'\n' || w.back() == L'\r' || w.back() == L'.')) w.pop_back();
    return strf("%s (error %lu)", utf8(w).c_str(), static_cast<unsigned long>(e));
}

std::wstring lower(std::wstring s) {
    for (auto& c : s) c = wchar_t(std::towlower(c));
    return s;
}

std::wstring registry_string(HDEVINFO set, SP_DEVINFO_DATA& d, DWORD prop) {
    wchar_t buf[1024] = {};
    DWORD type = 0;
    if (!SetupDiGetDeviceRegistryPropertyW(set, &d, prop, &type, reinterpret_cast<BYTE*>(buf), sizeof buf - 2, nullptr))
        return {};
    return buf;  // for REG_MULTI_SZ (hardware IDs) this is the first, most specific entry
}

// A Coolscan as Windows sees it, whatever driver (if any) it has.
struct Found {
    uint16_t pid = 0;
    std::wstring instance;  // device instance ID, e.g. USB\VID_04B0&PID_4000\5&1A2B...
    std::wstring service;   // driver service: "WinUSB" when usable; empty when none
    std::wstring location;
    bool problem = false;   // Device Manager shows a problem (e.g. no driver installed)
};

std::vector<Found> coolscans() {
    std::vector<Found> out;
    HDEVINFO set = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) throw TransportError("Could not list USB devices: " + win_error(GetLastError()));
    SP_DEVINFO_DATA d{};
    d.cbSize = sizeof d;
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &d); i++) {
        std::wstring hw = lower(registry_string(set, d, SPDRP_HARDWAREID));
        // "&mi_": one interface of a composite device, not the device itself.
        if (hw.find(L"vid_04b0&pid_") == std::wstring::npos || hw.find(L"&mi_") != std::wstring::npos) continue;
        uint16_t pid = uint16_t(std::wcstoul(hw.substr(hw.find(L"pid_") + 4, 4).c_str(), nullptr, 16));
        if (!product_name(pid)) continue;
        Found f;
        f.pid = pid;
        wchar_t id[MAX_DEVICE_ID_LEN] = {};
        if (CM_Get_Device_IDW(d.DevInst, id, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS) f.instance = id;
        f.service = registry_string(set, d, SPDRP_SERVICE);
        f.location = registry_string(set, d, SPDRP_LOCATION_INFORMATION);
        ULONG status = 0, code = 0;
        f.problem = CM_Get_DevNode_Status(&status, &code, d.DevInst, 0) == CR_SUCCESS && (status & DN_HAS_PROBLEM);
        out.push_back(f);
    }
    SetupDiDestroyDeviceInfoList(set);
    return out;
}

// The path CreateFile opens for this device instance.
std::wstring interface_path(const std::wstring& instance) {
    ULONG len = 0;
    if (CM_Get_Device_Interface_List_SizeW(&len, const_cast<GUID*>(&USB_DEVICE_GUID), const_cast<wchar_t*>(instance.c_str()),
                                           CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || len <= 1)
        return {};
    std::wstring list(len, L'\0');
    if (CM_Get_Device_Interface_ListW(const_cast<GUID*>(&USB_DEVICE_GUID), const_cast<wchar_t*>(instance.c_str()), &list[0],
                                      len, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS)
        return {};
    return list.c_str();  // the first path in the NUL-separated list
}

const char* DRIVER_HELP =
    "Windows needs its built-in WinUSB driver attached to the scanner (one time, no download). "
    "In FrameForty: Install Driver… (or Scanner > Install Scanner Driver…). On the command line, as administrator: "
    "coolscan-native driver install. Or by hand: open Device Manager, right-click the scanner (it may be under "
    "\"Other devices\" or \"Imaging devices\"), choose Update driver > Browse my computer for drivers > Let me pick "
    "from a list of available drivers on my computer > Universal Serial Bus devices > WinUsb Device, and confirm. "
    "Then try again.";

class WinUsbTransport : public Transport {
public:
    WinUsbTransport(const std::wstring& path, int timeout_ms, bool trace) : trace_(trace) {
        file_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) {
            DWORD e = GetLastError();
            throw TransportError(e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION
                                     ? "The scanner is in use by another program (VueScan, Nikon Scan, the Python app?)."
                                     : "Could not open the scanner: " + win_error(e));
        }
        if (!WinUsb_Initialize(file_, &usb_)) {
            DWORD e = GetLastError();
            close();
            throw TransportError("Could not start WinUSB for the scanner: " + win_error(e) + ". " + DRIVER_HELP);
        }
        USB_INTERFACE_DESCRIPTOR intf{};
        if (!WinUsb_QueryInterfaceSettings(usb_, 0, &intf)) {
            DWORD e = GetLastError();
            close();
            throw TransportError("Could not read the scanner's USB interface: " + win_error(e));
        }
        for (UCHAR k = 0; k < intf.bNumEndpoints; k++) {
            WINUSB_PIPE_INFORMATION p{};
            if (!WinUsb_QueryPipe(usb_, 0, k, &p) || p.PipeType != UsbdPipeTypeBulk) continue;
            if (USB_ENDPOINT_DIRECTION_IN(p.PipeId)) {
                if (!in_) { in_ = p.PipeId; mps_ = p.MaximumPacketSize; }
            } else if (!out_) {
                out_ = p.PipeId;
            }
        }
        if (!in_ || !out_) {
            close();
            throw TransportError("Scanner has no bulk IN/OUT endpoints; unexpected device.");
        }
        ULONG t = ULONG(timeout_ms);
        WinUsb_SetPipePolicy(usb_, in_, PIPE_TRANSFER_TIMEOUT, sizeof t, &t);
        WinUsb_SetPipePolicy(usb_, out_, PIPE_TRANSFER_TIMEOUT, sizeof t, &t);
        logf(Level::Debug, "Pipes: OUT 0x%02x, IN 0x%02x (max packet %d)", out_, in_, mps_);
    }

    ~WinUsbTransport() override { close(); }

    void write(const Bytes& data) override {
        if (trace_) logf(Level::Debug, "OUT %4zu: %s", data.size(), hex(data).c_str());
        ULONG done = 0;
        if (!WinUsb_WritePipe(usb_, out_, const_cast<UCHAR*>(data.data()), ULONG(data.size()), &done, nullptr) ||
            done != data.size()) {
            DWORD e = GetLastError();
            recover(out_);
            throw TransportError("USB write failed: " + win_error(e));
        }
    }

    Bytes read(size_t size) override {
        Bytes buf(size);
        ULONG n = 0;
        double t0 = now_s();
        // Returns early on a short packet, like the macOS ReadPipe: the protocol layer
        // loops for image data, which the firmware sends in 4094-byte bursts.
        if (!WinUsb_ReadPipe(usb_, in_, buf.data(), ULONG(size), &n, nullptr)) {
            DWORD e = GetLastError();
            recover(in_);
            throw TransportError(strf("USB read of %zu bytes failed: %s", size, win_error(e).c_str()));
        }
        buf.resize(n);
        if (trace_)
            logf(Level::Debug, "IN  %4lu/%zu (%.0f ms): %s", static_cast<unsigned long>(n), size, (now_s() - t0) * 1000,
                 hex(buf).c_str());
        return buf;
    }

    void close() override {
        if (usb_) {
            WinUsb_Free(usb_);
            usb_ = nullptr;
        }
        if (file_ != INVALID_HANDLE_VALUE) {
            CloseHandle(file_);
            file_ = INVALID_HANDLE_VALUE;
        }
    }

private:
    void recover(UCHAR pipe) {
        // After a timeout or stall the pipe must be cleared before it can be used again.
        WinUsb_AbortPipe(usb_, pipe);
        WinUsb_ResetPipe(usb_, pipe);
    }

    HANDLE file_ = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE usb_ = nullptr;
    UCHAR in_ = 0, out_ = 0;
    int mps_ = 0;
    bool trace_;
};

}  // namespace

std::vector<UsbDevice> find_devices() {
    std::vector<UsbDevice> out;
    for (auto& f : coolscans()) {
        std::string where = f.location.empty() ? utf8(f.instance) : utf8(f.location);
        if (lower(f.service) != L"winusb")
            where += f.service.empty() ? "; no driver: needs WinUSB" : "; driver " + utf8(f.service) + ": needs WinUSB";
        out.push_back({f.pid, product_name(f.pid), where});
    }
    return out;
}

std::unique_ptr<Transport> open_usb(int timeout_ms, bool trace, bool quiet) {
    auto found = coolscans();
    if (found.empty())
        throw DeviceNotFound("No Nikon Coolscan found on USB (looking for 04b0:4000/4001/4002). "
                             "Check the cable and power. After power-on the scanner can take a while to appear.");
    const Found& f = found[0];
    if (lower(f.service) != L"winusb") {
        std::string now = f.service.empty() ? "no driver" : "the \"" + utf8(f.service) + "\" driver";
        throw TransportError(strf("Found the %s, but it has %s. %s", product_name(f.pid), now.c_str(), DRIVER_HELP));
    }
    std::wstring path = interface_path(f.instance);
    if (path.empty())
        throw TransportError(strf("Found the %s with WinUSB, but Windows offers no way to open it%s. Unplug the "
                                  "scanner, plug it back in and try again.",
                                  product_name(f.pid), f.problem ? " (Device Manager reports a problem)" : ""));
    auto t = std::make_unique<WinUsbTransport>(path, timeout_ms, trace);
    if (!quiet) logf(Level::Info, "Using %s", product_name(f.pid));
    return t;
}

}  // namespace cs
