// SPDX-License-Identifier: GPL-2.0-only
// Keeps the computer from idle-sleeping while a long job runs (port of coolscan/awake.py).
// Real 2026-12-12: macOS slept 27 minutes in the middle of a strip scan. macOS: an IOKit
// power assertion; Windows: a power request (each released with the object, or by the
// system if the process dies).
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
    [[maybe_unused]] unsigned id_ = 0;         // macOS assertion
    [[maybe_unused]] void* handle_ = nullptr;  // Windows power request
    [[maybe_unused]] int fd_ = -1;             // Linux: pipe to the inhibitor process (id_)
    bool held_ = false;
};

}  // namespace cs
