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

struct TransportError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// No Coolscan on USB at all (switched off, unplugged, or still starting up).
struct DeviceNotFound : TransportError {
    using TransportError::TransportError;
};

class Transport {
public:
    virtual ~Transport() = default;
    virtual void write(const Bytes& data) = 0;
    virtual Bytes read(size_t size) = 0;  // may return fewer bytes (short packet)
    virtual void close() {}
};

struct UsbDevice {
    uint16_t pid = 0;
    std::string name;      // e.g. "LS-40 ED (Coolscan IV ED)"
    std::string location;  // OS-specific location, for messages
};

// Coolscans on USB. Throws TransportError if USB can't be queried at all.
std::vector<UsbDevice> find_devices();

// Opens the first Coolscan found and claims its interface. Native per OS: IOKit on
// macOS (usb_macos.cpp), WinUSB on Windows, usbfs on Linux. No libusb.
// `quiet`: don't log which scanner is used (status polls).
std::unique_ptr<Transport> open_usb(int timeout_ms = 30000, bool trace = false, bool quiet = false);

}  // namespace cs
