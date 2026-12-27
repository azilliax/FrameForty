// SPDX-License-Identifier: GPL-2.0-only
// Shared basics: logging, errors, byte helpers.
#pragma once

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

// printf-style format checking where the compiler offers it (not MSVC).
#if defined(__GNUC__) || defined(__clang__)
#define CS_PRINTF(fmt, args) __attribute__((format(printf, fmt, args)))
#else
#define CS_PRINTF(fmt, args)
#endif

namespace cs {

using Bytes = std::vector<uint8_t>;

enum class Level { Debug = 0, Info = 1, Warning = 2, Error = 3 };

// Where log messages go. The CLI prints them; the app shows them in its log view.
using LogSink = std::function<void(Level, const std::string&)>;
void set_log_sink(LogSink sink);  // empty: stderr. The sink runs on any thread, under the log lock
void set_log_level(Level min);  // messages below this are dropped (default Info)
bool log_enabled(Level lvl);    // to skip building a message that would be dropped
void logf(Level lvl, const char* fmt, ...) CS_PRINTF(2, 3);
std::string strf(const char* fmt, ...) CS_PRINTF(1, 2);  // printf into a std::string
// "12 00 ab", at most `limit` bytes, then how many more there were.
std::string hex(const uint8_t* p, size_t n, size_t limit = 64);
inline std::string hex(const Bytes& b, size_t limit = 64) { return hex(b.data(), b.size(), limit); }

// Paths are UTF-8 everywhere in the engine. These open and test them so that names with
// non-ASCII characters also work on Windows (where fopen takes the ANSI code page).
std::FILE* open_file(const std::string& path, const char* mode);  // nullptr on failure, errno set
bool file_exists(const std::string& path);

// Progress and cancellation for long jobs (scans, processing). `fraction` is 0..1, or < 0
// when unknown. Return false to ask the job to stop at the next safe point.
using Progress = std::function<bool(const std::string& stage, double fraction)>;

struct Cancelled : std::runtime_error {
    Cancelled() : std::runtime_error("cancelled") {}
};

// Big-endian, as in the scanner's commands and replies.
inline void put16(Bytes& b, uint32_t v) { b.push_back(uint8_t(v >> 8)); b.push_back(uint8_t(v)); }
inline void put24(Bytes& b, uint32_t v) { b.push_back(uint8_t(v >> 16)); put16(b, v & 0xFFFF); }
inline void put32(Bytes& b, uint32_t v) { put16(b, v >> 16); put16(b, v & 0xFFFF); }
inline uint32_t get16(const uint8_t* p) { return (uint32_t(p[0]) << 8) | p[1]; }
inline uint32_t get32(const uint8_t* p) { return (get16(p) << 16) | get16(p + 2); }
Bytes from_hex(const char* text);  // "12 00 00" -> bytes; other characters are skipped

double now_s();  // monotonic seconds
void sleep_s(double s);

}  // namespace cs
