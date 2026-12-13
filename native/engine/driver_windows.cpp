// SPDX-License-Identifier: GPL-2.0-only
// Attaching and removing Windows' inbox WinUSB driver for the scanner (see driver.hpp).
#include "driver.hpp"

#include "transport.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
// Wide SetupAPI throughout: DiInstallDevice has no A/W pair and takes the structure the
// UNICODE setting picks, so it must be the wide one here.
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
// (windows.h first)
#include <cfgmgr32.h>
#include <newdev.h>
#include <setupapi.h>

#include <cwctype>
#include <stdexcept>
#include <vector>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "newdev.lib")
#pragma comment(lib, "advapi32.lib")

namespace cs {

namespace {

// GUID_DEVCLASS_USBDEVICE: "Universal Serial Bus devices", the class winusb.inf installs into.
const wchar_t* USBDEVICE_CLASS = L"{88BAE032-5A81-49F0-BC3D-A4FF138216D6}";
const GUID USBDEVICE_GUID = {0x88BAE032, 0x5A81, 0x49F0, {0xBC, 0x3D, 0xA4, 0xFF, 0x13, 0x82, 0x16, 0xD6}};
// The hardware ID winusb.inf's "WinUsb Device" entry is listed under.
const wchar_t* WINUSB_ID = L"usb\\ms_comp_winusb";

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
    return strf("%s (error 0x%lx)", utf8(w).c_str(), static_cast<unsigned long>(e));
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
    return buf;
}

// A device information set, destroyed on scope exit.
struct DevSet {
    HDEVINFO h;
    explicit DevSet(bool present_only) {
        h = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | (present_only ? DIGCF_PRESENT : 0));
        if (h == INVALID_HANDLE_VALUE) throw std::runtime_error("Could not list USB devices: " + win_error(GetLastError()));
    }
    ~DevSet() { SetupDiDestroyDeviceInfoList(h); }
    DevSet(const DevSet&) = delete;
    DevSet& operator=(const DevSet&) = delete;
};

struct Node {
    SP_DEVINFO_DATA data{};
    uint16_t pid = 0;
    std::wstring instance, service;
};

// The Coolscans in `set` (the device itself, not an interface of a composite device).
std::vector<Node> coolscan_nodes(HDEVINFO set) {
    std::vector<Node> out;
    SP_DEVINFO_DATA d{};
    d.cbSize = sizeof d;
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &d); i++) {
        std::wstring hw = lower(registry_string(set, d, SPDRP_HARDWAREID));
        if (hw.find(L"vid_04b0&pid_") == std::wstring::npos || hw.find(L"&mi_") != std::wstring::npos) continue;
        uint16_t pid = uint16_t(std::wcstoul(hw.substr(hw.find(L"pid_") + 4, 4).c_str(), nullptr, 16));
        if (!product_name(pid)) continue;
        Node n;
        n.data = d;
        n.pid = pid;
        wchar_t id[MAX_DEVICE_ID_LEN] = {};
        if (CM_Get_Device_IDW(d.DevInst, id, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS) n.instance = id;
        n.service = registry_string(set, d, SPDRP_SERVICE);
        out.push_back(n);
    }
    return out;
}

bool is_winusb(const std::wstring& service) { return lower(service) == L"winusb"; }

void require_admin(const char* what) {
    if (!is_elevated())
        throw std::runtime_error(strf("%s the scanner driver needs administrator rights.", what));
}

// Has Windows look for new or changed hardware ("Scan for hardware changes").
void rescan() {
    DEVINST root = 0;
    if (CM_Locate_DevNodeW(&root, nullptr, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS)
        CM_Reenumerate_DevNode(root, CM_REENUMERATE_SYNCHRONOUS);
}

}  // namespace

std::string DriverStatus::describe() const {
    switch (state) {
    case DriverState::NoDevice: return "No Nikon Coolscan found on USB.";
    case DriverState::None: return product + ": no driver (needs WinUSB).";
    case DriverState::WinUsb: return product + ": WinUSB driver installed.";
    case DriverState::Other: return product + ": uses the \"" + service + "\" driver, not WinUSB.";
    }
    return {};
}

bool is_elevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION e{};
    DWORD n = 0;
    bool ok = GetTokenInformation(token, TokenElevation, &e, sizeof e, &n) && e.TokenIsElevated;
    CloseHandle(token);
    return ok;
}

DriverStatus driver_status() {
    DevSet set(true);
    auto nodes = coolscan_nodes(set.h);
    DriverStatus s;
    if (nodes.empty()) return s;
    const Node& n = nodes[0];
    s.product = product_name(n.pid);
    s.service = utf8(n.service);
    s.state = n.service.empty() ? DriverState::None : is_winusb(n.service) ? DriverState::WinUsb : DriverState::Other;
    return s;
}

std::string install_driver() {
    require_admin("Installing");
    DevSet set(true);
    auto nodes = coolscan_nodes(set.h);
    if (nodes.empty())
        throw DeviceNotFound("No Nikon Coolscan found on USB. Connect the scanner, switch it on, wait about 30 seconds "
                             "and try again.");
    Node n = nodes[0];
    const char* product = product_name(n.pid);
    if (is_winusb(n.service)) return strf("The %s already has the WinUSB driver.", product);
    logf(Level::Info, "Installing WinUSB for the %s (%s; driver now: %s)", product, utf8(n.instance).c_str(),
         n.service.empty() ? "none" : utf8(n.service).c_str());

    // Into "Universal Serial Bus devices", the class winusb.inf's driver belongs to, so the
    // class driver list below can offer it (Device Manager does the same when a class is
    // picked from "Let me pick").
    const DWORD class_bytes = DWORD((wcslen(USBDEVICE_CLASS) + 1) * sizeof(wchar_t));
    if (!IsEqualGUID(n.data.ClassGuid, USBDEVICE_GUID) &&
        !SetupDiSetDeviceRegistryPropertyW(set.h, &n.data, SPDRP_CLASSGUID,
                                           reinterpret_cast<const BYTE*>(USBDEVICE_CLASS), class_bytes))
        throw std::runtime_error("Could not move the scanner into Universal Serial Bus devices: " + win_error(GetLastError()));

    // Only winusb.inf, and its "excluded from selection" entries too (WinUsb Device is one).
    SP_DEVINSTALL_PARAMS_W p{};
    p.cbSize = sizeof p;
    if (!SetupDiGetDeviceInstallParamsW(set.h, &n.data, &p))
        throw std::runtime_error("Could not prepare the driver installation: " + win_error(GetLastError()));
    wchar_t windir[MAX_PATH] = {};
    GetWindowsDirectoryW(windir, MAX_PATH);
    std::wstring inf = std::wstring(windir) + L"\\INF\\winusb.inf";
    if (GetFileAttributesW(inf.c_str()) == INVALID_FILE_ATTRIBUTES)
        throw std::runtime_error("Windows' WinUSB driver (" + utf8(inf) + ") is missing.");
    wcsncpy_s(p.DriverPath, inf.c_str(), _TRUNCATE);
    p.Flags |= DI_ENUMSINGLEINF;
    p.FlagsEx |= DI_FLAGSEX_ALLOWEXCLUDEDDRVS;
    if (!SetupDiSetDeviceInstallParamsW(set.h, &n.data, &p))
        throw std::runtime_error("Could not prepare the driver installation: " + win_error(GetLastError()));
    if (!SetupDiBuildDriverInfoList(set.h, &n.data, SPDIT_CLASSDRIVER))
        throw std::runtime_error("Could not read Windows' WinUSB driver: " + win_error(GetLastError()));

    // The WinUsb Device entry: found by its hardware ID, not its (translated) name.
    SP_DRVINFO_DATA_W drv{};
    drv.cbSize = sizeof drv;
    bool found = false;
    for (DWORD i = 0; !found && SetupDiEnumDriverInfoW(set.h, &n.data, SPDIT_CLASSDRIVER, i, &drv); i++) {
        DWORD need = 0;
        SetupDiGetDriverInfoDetailW(set.h, &n.data, &drv, nullptr, 0, &need);
        if (need == 0) continue;
        std::vector<BYTE> buf(need);
        auto* detail = reinterpret_cast<SP_DRVINFO_DETAIL_DATA_W*>(buf.data());
        detail->cbSize = sizeof(SP_DRVINFO_DETAIL_DATA_W);
        if (!SetupDiGetDriverInfoDetailW(set.h, &n.data, &drv, detail, need, nullptr)) continue;
        // HardwareID: a REG_MULTI_SZ list, first entry at CompatIDsOffset 0
        found = lower(detail->HardwareID) == WINUSB_ID;
    }
    if (!found) {
        SetupDiDestroyDriverInfoList(set.h, &n.data, SPDIT_CLASSDRIVER);
        throw std::runtime_error("Windows' winusb.inf doesn't offer the WinUsb Device driver.");
    }
    if (!SetupDiSetSelectedDriverW(set.h, &n.data, &drv)) {
        DWORD e = GetLastError();
        SetupDiDestroyDriverInfoList(set.h, &n.data, SPDIT_CLASSDRIVER);
        throw std::runtime_error("Could not select the WinUSB driver: " + win_error(e));
    }
    BOOL reboot = FALSE;
    if (!DiInstallDevice(nullptr, set.h, &n.data, &drv, 0, &reboot)) {
        DWORD e = GetLastError();
        SetupDiDestroyDriverInfoList(set.h, &n.data, SPDIT_CLASSDRIVER);
        throw std::runtime_error("Windows refused to install the WinUSB driver: " + win_error(e));
    }
    SetupDiDestroyDriverInfoList(set.h, &n.data, SPDIT_CLASSDRIVER);
    std::string msg = strf("Installed the WinUSB driver for the %s.", product);
    if (reboot) msg += " Windows asks for a restart before the scanner can be used.";
    return msg;
}

std::string remove_driver() {
    require_admin("Removing");
    // Not only present devices: a scanner that is unplugged now keeps its driver setting.
    DevSet set(false);
    auto nodes = coolscan_nodes(set.h);
    int removed = 0;
    std::vector<std::string> other;
    const char* product = nullptr;
    for (auto& n : nodes) {
        if (!n.service.empty() && !is_winusb(n.service)) {
            other.push_back(utf8(n.service));
            continue;
        }
        logf(Level::Info, "Removing the scanner's device entry %s (driver: %s)", utf8(n.instance).c_str(),
             n.service.empty() ? "none" : utf8(n.service).c_str());
        BOOL reboot = FALSE;
        if (!DiUninstallDevice(nullptr, set.h, &n.data, 0, &reboot))
            throw std::runtime_error("Windows refused to remove the scanner's driver: " + win_error(GetLastError()));
        product = product_name(n.pid);
        removed++;
    }
    if (removed == 0) {
        if (!other.empty())
            return "The scanner uses the \"" + other[0] + "\" driver, not WinUSB. FrameForty only removes the WinUSB "
                   "driver it uses; change other drivers in Device Manager.";
        return "No Nikon Coolscan is set up on this computer: there is no driver to remove.";
    }
    rescan();  // a connected scanner comes back at once, without a driver
    std::string msg = strf("Removed the WinUSB driver from the %s. Windows now lists it under Other devices, "
                           "without a driver, as before it was installed.", product);
    return msg;
}

}  // namespace cs
