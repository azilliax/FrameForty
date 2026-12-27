// SPDX-License-Identifier: GPL-2.0-only
#include "common.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <atomic>
#include <mutex>
#include <thread>

namespace cs {

namespace {
std::mutex g_log_mutex;
LogSink g_sink;
std::atomic<Level> g_min{Level::Info};  // read by every thread that logs, without the lock

std::string vstrf(const char* fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    int n = std::vsnprintf(nullptr, 0, fmt, ap2);
    va_end(ap2);
    std::string s(n > 0 ? size_t(n) : 0, '\0');
    if (n > 0) std::vsnprintf(&s[0], size_t(n) + 1, fmt, ap);
    return s;
}
}  // namespace

std::FILE* open_file(const std::string& path, const char* mode) {
#ifdef _WIN32
    std::wstring wmode(mode, mode + std::strlen(mode));
    return _wfopen(std::filesystem::u8path(path).c_str(), wmode.c_str());
#else
    return std::fopen(path.c_str(), mode);
#endif
}

bool file_exists(const std::string& path) {
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::u8path(path), ec);
}

void set_log_sink(LogSink sink) {
    std::lock_guard<std::mutex> lk(g_log_mutex);
    g_sink = std::move(sink);
}

void set_log_level(Level min) { g_min = min; }
bool log_enabled(Level lvl) { return lvl >= g_min; }

void logf(Level lvl, const char* fmt, ...) {
    if (lvl < g_min) return;
    va_list ap;
    va_start(ap, fmt);
    std::string msg = vstrf(fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_log_mutex);
    if (g_sink) {
        g_sink(lvl, msg);
    } else {
        std::fprintf(stderr, "%s%s\n", lvl == Level::Warning ? "Warning: " : lvl == Level::Error ? "Error: " : "",
                     msg.c_str());
    }
}

std::string strf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::string s = vstrf(fmt, ap);
    va_end(ap);
    return s;
}

std::string hex(const uint8_t* p, size_t n, size_t limit) {
    std::string s;
    size_t m = n < limit ? n : limit;
    char buf[4];
    for (size_t i = 0; i < m; i++) {
        std::snprintf(buf, sizeof buf, i ? " %02x" : "%02x", p[i]);
        s += buf;
    }
    if (n > limit) s += strf(" ... (+%zu bytes)", n - limit);
    return s;
}

Bytes from_hex(const char* text) {
    Bytes out;
    int hi = -1;
    for (const char* c = text; *c; c++) {
        int v = (*c >= '0' && *c <= '9') ? *c - '0' : (*c >= 'a' && *c <= 'f') ? *c - 'a' + 10
              : (*c >= 'A' && *c <= 'F') ? *c - 'A' + 10 : -1;
        if (v < 0) continue;
        if (hi < 0) { hi = v; } else { out.push_back(uint8_t(hi << 4 | v)); hi = -1; }
    }
    return out;
}

double now_s() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

void sleep_s(double s) {
    if (s > 0) std::this_thread::sleep_for(std::chrono::duration<double>(s));
}

}  // namespace cs
