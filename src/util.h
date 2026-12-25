// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Errors, text, numbers and time: what the standard library leaves out.
#ifndef VERBS3_UTIL_H_
#define VERBS3_UTIL_H_

#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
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
[[gnu::format(printf, 1, 2)]] std::string StrFormat(const char* format, ...);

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
// A header or a parameter of a query.
struct NamedText {
  std::string name;
  std::string value;

  // By name, then by value.
  friend std::strong_ordering operator<=>(const NamedText& left,
                                          const NamedText& right) = default;
};
// In a certain order, and with any number of values for a name.
using NamedTexts = std::vector<NamedText>;
// By name, with one value for each.
using StringMap = std::map<std::string, std::string>;

// Returns the text in lower case. Changes only the letters of ASCII.
std::string ToLower(std::string text);
// Returns the text without spaces and line ends around it.
std::string Trim(const std::string& text);
// Returns the first of these texts that isn't empty, or an empty string if all
// are.
std::string FirstNonEmpty(std::initializer_list<std::string> choices);

// Returns the first line of a small file, or an empty string if it can't be
// read.
std::string ReadLine(const std::string& path);

// Fills memory with numbers that are different every time, but not good enough
// for secrets.
void FillRandom(void* data, size_t size);

// How many bytes these units have.
inline constexpr uint64_t kKib = 1024;
inline constexpr uint64_t kMib = 1024 * kKib;
inline constexpr uint64_t kGib = 1024 * kMib;

// Returns another number for every number. Those of neighbors have nothing
// visible in common. The factor is 2^64 divided by the golden ratio.
constexpr uint64_t SpreadBits(uint64_t number) {
  return number * 0x9E3779B97F4A7C15ULL;
}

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
