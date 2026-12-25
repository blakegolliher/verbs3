// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Errors, text, numbers and time: what the standard library leaves out.
#ifndef VERBS3_UTIL_H_
#define VERBS3_UTIL_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace verbs3 {

// What went wrong, in words for the user. CONTRIBUTING.md says how this program
// uses exceptions.
class Error : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Throws an Error for a system call that failed, such as "<what>: No such file
// or directory".
[[noreturn]] void ThrowSystemError(int error, const std::string& what);

// Formats like printf().
std::string StrFormat(const char* format, ...)
    __attribute__((format(printf, 1, 2)));

// Returns text such as "1.0 MiB" for 1048576.
std::string HumanBytes(uint64_t bytes);

// Returns a number of bytes as a server states it: nothing but decimal digits,
// and it must fit. Otherwise returns nothing.
std::optional<uint64_t> ParseByteCount(std::string_view text);
// Returns the number that `text` is, or nothing if it is anything else or isn't
// from `min` to `max`.
std::optional<int> ParseInt(std::string_view text, int min, int max);

// Returns what is between the separators, without the spaces around it. That is
// at least one part, which can be empty.
std::vector<std::string> Split(const std::string& text, char separator);
// Changes only the letters of ASCII.
std::string ToLower(std::string text);
// Returns the text without spaces and line ends around it.
std::string Trim(const std::string& text);
// Returns an empty string if all are empty.
std::string FirstNonEmpty(std::initializer_list<std::string> choices);

// Returns the first line of a small file, or an empty string if it can't be
// read.
std::string ReadLine(const std::string& path);

// Fills memory with numbers that are different every time, but not good enough
// for secrets.
void FillRandom(void* data, size_t size);

inline constexpr uint64_t kMib = 1 << 20;

// Returns the first multiple of `unit` that is at least `number`.
constexpr uint64_t RoundUp(uint64_t number, uint64_t unit) {
  return (number + unit - 1) / unit * unit;
}

// Returns the seconds since some moment in the past. Setting the clock of the
// system doesn't change them.
inline double Now() {
  const auto time = std::chrono::steady_clock::now().time_since_epoch();
  return std::chrono::duration<double>(time).count();
}

}  // namespace verbs3

#endif  // VERBS3_UTIL_H_
