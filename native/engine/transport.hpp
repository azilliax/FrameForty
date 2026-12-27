// SPDX-License-Identifier: GPL-2.0-only
// USB transport: the bulk OUT / IN pipes the protocol layer talks through.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "common.hpp"

namespace cs {

constexpr uint16_t NIKON_VID = 0x04B0;
const char* product_name(uint16_t pid);  // nullptr if not a supported Coolscan

// USB failed: the device couldn't be listed, opened or claimed, or a transfer failed.
struct TransportError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// No Coolscan on USB at all (switched off, unplugged, or still starting up).
struct DeviceNotFound : TransportError {
    using TransportError::TransportError;
};

// A connection to one scanner: blocking transfers on its bulk pipes, each with the
// timeout given to open_usb. When a transfer fails the USB transports clear the pipe, so
// the next can go ahead, and throw TransportError. The simulator is a Transport too.
class Transport {
public:
    virtual ~Transport() = default;
    virtual void write(const Bytes& data) = 0;
    virtual Bytes read(size_t size) = 0;  // may return fewer bytes (short packet)
    virtual void close() {}  // releases the device; may be called more than once
};

// A Coolscan found on USB (find_devices).
struct UsbDevice {
    uint16_t pid = 0;
    std::string name;      // e.g. "LS-40 ED (Coolscan IV ED)"
    std::string location;  // OS-specific location, for messages
};

// Coolscans on USB. Throws TransportError if USB can't be queried at all.
std::vector<UsbDevice> find_devices();

// Opens the first Coolscan found and claims its interface. Native per OS: IOKit on
// macOS (usb_macos.cpp), WinUSB on Windows, usbfs on Linux. No libusb.
// `timeout_ms`: per transfer. `trace`: log every transfer (Debug level).
// `quiet`: don't log which scanner is used (status polls). Throws DeviceNotFound if
// there's none, TransportError if it can't be opened.
std::unique_ptr<Transport> open_usb(int timeout_ms = 30000, bool trace = false, bool quiet = false);

}  // namespace cs
