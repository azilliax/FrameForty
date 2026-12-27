// SPDX-License-Identifier: GPL-2.0-only
// Windows only (driver_windows.cpp): attach Windows' own WinUSB driver to the scanner, or
// take it off again. macOS and Linux need no driver; there these aren't built.
//
// Install does what Device Manager's "Update driver > Let me pick > Universal Serial Bus
// devices > WinUsb Device" does: it selects the WinUsb Device driver from Windows' inbox
// winusb.inf and installs it on the scanner's device node. Nothing is downloaded and no
// driver package is added to Windows (so there's nothing to sign or trust).
//
// Remove undoes it: it uninstalls the scanner's device node and rescans, and since no driver
// that comes with Windows matches the scanner, it comes back as before: under "Other
// devices", without a driver. It only acts on a scanner using WinUSB (or with no driver),
// never on another driver, and never removes winusb.inf, which belongs to Windows.
//
// Both need administrator rights.
#pragma once

#include <string>

namespace cs {

// NoDevice: no Coolscan on USB; None: it has no driver; WinUsb: ready; Other: another driver.
enum class DriverState { NoDevice, None, WinUsb, Other };

struct DriverStatus {
    DriverState state = DriverState::NoDevice;
    std::string product;   // e.g. "LS-40 ED (Coolscan IV ED)"
    std::string service;   // the driver's service name, "" if none
    std::string describe() const;  // one line for people
};

DriverStatus driver_status();  // of the first Coolscan found
bool is_elevated();            // this process runs with administrator rights

// Each returns a sentence saying what was done (or that nothing needed doing); throws
// DeviceNotFound if there's no scanner (install) and std::runtime_error on failure.
std::string install_driver();
std::string remove_driver();

}  // namespace cs
