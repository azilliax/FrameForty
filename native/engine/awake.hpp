// SPDX-License-Identifier: GPL-2.0-only
// Keeps the computer from idle-sleeping while a long job runs (port of coolscan/awake.py).
// Real 2026-12-12: macOS slept 27 minutes in the middle of a strip scan. macOS: an IOKit
// power assertion (released with the object, or by the system if the process dies).
#pragma once

#include <string>

namespace cs {

class KeepAwake {
public:
    explicit KeepAwake(const std::string& reason);
    ~KeepAwake();
    KeepAwake(const KeepAwake&) = delete;
    KeepAwake& operator=(const KeepAwake&) = delete;

private:
    unsigned id_ = 0;
    bool held_ = false;
};

}  // namespace cs
