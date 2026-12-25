// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace verbs3 {

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// For calls that failed: "<what>: No such file or directory"
[[noreturn]] void ThrowSystemError(int error, const std::string& what);

// printf into a std::string
std::string StrFormat(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

std::string HumanBytes(uint64_t n);          // 1048576 -> "1.0 MiB"
// A number of bytes as a server states it: nothing but decimal digits, and it must fit
std::optional<uint64_t> ParseByteCount(std::string_view s);
std::string ToLower(std::string s);
std::string Trim(const std::string& s);
std::string ReadLine(const std::string& path); // first line of a small file, "" if unreadable
uint64_t AvailableMemory();                  // MemAvailable, in bytes
uint64_t LockableMemory();                   // the memlock limit, UINT64_MAX if there is none
void FillRandom(void* buf, size_t len);

inline constexpr uint64_t kMib = 1024 * 1024;

inline uint64_t RoundUp(uint64_t n, uint64_t unit) { return (n + unit - 1) / unit * unit; }

inline double Now()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

} // namespace verbs3
