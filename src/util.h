// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// For calls that failed: "<what>: No such file or directory"
[[noreturn]] void throwSystemError(int error, const std::string& what);

// printf into a std::string
std::string strf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

std::string humanBytes(uint64_t n);          // 1048576 -> "1.0 MiB"
uint64_t parseSize(const std::string& s);    // "16M", "16MiB" and "16777216" are the same
// A number of bytes as a server states it: nothing but decimal digits, and it must fit
std::optional<uint64_t> parseByteCount(std::string_view s);
std::string toLower(std::string s);
std::string trim(const std::string& s);
std::string readLine(const std::string& path); // first line of a small file, "" if unreadable
uint64_t availableMemory();                  // MemAvailable, in bytes
uint64_t lockableMemory();                   // the memlock limit, UINT64_MAX if there is none
void fillRandom(void* buf, size_t len);

inline constexpr uint64_t MIB = 1024 * 1024;

inline uint64_t roundUp(uint64_t n, uint64_t unit) { return (n + unit - 1) / unit * unit; }

inline double now()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}
