// SPDX-License-Identifier: GPL-2.0-only
// macOS: an IOKit power assertion against idle sleep.
#include "awake.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>

#include "common.hpp"

namespace cs {

KeepAwake::KeepAwake(const std::string& reason) {
    CFStringRef name = CFStringCreateWithCString(nullptr, ("FrameForty: " + reason).c_str(), kCFStringEncodingUTF8);
    IOPMAssertionID id = 0;
    // Idle sleep only: the display may still sleep, as with `caffeinate -i`.
    IOReturn r = IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleSystemSleep, kIOPMAssertionLevelOn,
                                             name, &id);
    CFRelease(name);
    held_ = r == kIOReturnSuccess;
    id_ = id;
    if (!held_) logf(Level::Debug, "keep-awake: assertion failed (0x%08x)", r);  // failures are ignored
}

KeepAwake::~KeepAwake() {
    if (held_) IOPMAssertionRelease(IOPMAssertionID(id_));
}

}  // namespace cs
