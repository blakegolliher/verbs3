// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_UTIL_H_
#define VERBS3_UTIL_H_

#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace verbs3 {

struct Error : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// For calls that failed: "<what>: No such file or directory"
[[noreturn]] void ThrowSystemError(int error, const std::string& what);

// printf into a std::string
std::string StrFormat(const char* fmt, ...)
    __attribute__((format(printf, 1, 2)));

std::string HumanBytes(uint64_t n);  // 1048576 -> "1.0 MiB"
// A number of bytes as a server states it: nothing but decimal digits, and it
// must fit
std::optional<uint64_t> ParseByteCount(std::string_view s);
// Returns the number that `text` is, or nothing if it is anything else or isn't
// from `min` to `max`.
std::optional<int> ParseInt(std::string_view text, int min, int max);
// Returns what is between the separators, without the spaces around it. That is
// at least one part, which can be empty.
std::vector<std::string> Split(const std::string& text, char separator);
std::string ToLower(std::string s);
std::string Trim(const std::string& s);
// "" if all are empty
std::string FirstNonEmpty(std::initializer_list<std::string> choices);
// first line of a small file, "" if unreadable
std::string ReadLine(const std::string& path);
void FillRandom(void* buf, size_t len);

inline constexpr uint64_t kMib = 1024 * 1024;

inline uint64_t RoundUp(uint64_t n, uint64_t unit) {
  return (n + unit - 1) / unit * unit;
}

inline double Now() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

}  // namespace verbs3

#endif  // VERBS3_UTIL_H_
