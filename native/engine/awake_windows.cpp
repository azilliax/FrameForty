// SPDX-License-Identifier: GPL-2.0-only
// Windows: a system-required power request (as SetThreadExecutionState, but tied to this
// object rather than a thread, and listed with its reason by `powercfg /requests`).
#include "awake.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "common.hpp"

namespace cs {

KeepAwake::KeepAwake(const std::string& reason) {
    std::string text = "FrameForty: " + reason;
    int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    std::wstring w(size_t(n > 0 ? n : 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, &w[0], n);
    REASON_CONTEXT ctx{};
    ctx.Version = POWER_REQUEST_CONTEXT_VERSION;
    ctx.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
    ctx.Reason.SimpleReasonString = &w[0];
    HANDLE h = PowerCreateRequest(&ctx);
    if (h != INVALID_HANDLE_VALUE && PowerSetRequest(h, PowerRequestSystemRequired)) {
        handle_ = h;
        held_ = true;
    } else {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        logf(Level::Debug, "keep-awake: power request failed (%lu)", static_cast<unsigned long>(GetLastError()));
    }
}

KeepAwake::~KeepAwake() {
    if (held_) {
        PowerClearRequest(static_cast<HANDLE>(handle_), PowerRequestSystemRequired);
        CloseHandle(static_cast<HANDLE>(handle_));
    }
}

}  // namespace cs
