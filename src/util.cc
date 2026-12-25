// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "util.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace verbs3 {

void ThrowSystemError(int error, const std::string& what) {
  throw Error(what + ": " + std::generic_category().message(error));
}

std::string StrFormat(const char* format, ...) {
  va_list arguments;
  va_start(arguments, format);
  va_list same_arguments;
  va_copy(same_arguments, arguments);
  const int size = std::vsnprintf(nullptr, 0, format, arguments);
  va_end(arguments);
  std::string text(static_cast<size_t>(std::max(size, 0)), '\0');
  // The string has room for the zero at the end.
  std::vsnprintf(text.data(), text.size() + 1, format, same_arguments);
  va_end(same_arguments);
  return text;
}

std::string HumanBytes(uint64_t bytes) {
  constexpr const char* kUnits[] = {"KiB", "MiB", "GiB", "TiB", "PiB"};
  if (bytes < 1024) {
    return std::to_string(bytes) + " B";
  }
  double number = static_cast<double>(bytes) / 1024;
  size_t unit = 0;
  while (number >= 1024 && unit + 1 < std::size(kUnits)) {
    number /= 1024;
    ++unit;
  }
  return StrFormat("%.1f %s", number, kUnits[unit]);
}

std::optional<uint64_t> ParseByteCount(std::string_view text) {
  uint64_t number = 0;
  const char* const end = text.data() + text.size();
  // This takes no sign and no spaces.
  const auto [stop, error] = std::from_chars(text.data(), end, number);
  if (error != std::errc() || stop != end) {
    return std::nullopt;
  }
  return number;
}

std::optional<int> ParseInt(std::string_view text, int min, int max) {
  int number = 0;
  const char* const end = text.data() + text.size();
  const auto [stop, error] = std::from_chars(text.data(), end, number);
  if (error != std::errc() || stop != end || number < min || number > max) {
    return std::nullopt;
  }
  return number;
}

std::vector<std::string> Split(const std::string& text, char separator) {
  std::vector<std::string> parts;
  size_t start = 0;
  while (true) {
    const size_t end = std::min(text.find(separator, start), text.size());
    parts.push_back(Trim(text.substr(start, end - start)));
    if (end == text.size()) {
      return parts;
    }
    start = end + 1;
  }
}

std::string ToLower(std::string text) {
  for (char& character : text) {
    character =
        static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
  }
  return text;
}

std::string Trim(const std::string& text) {
  constexpr char kSpaces[] = " \t\r\n";
  const size_t first = text.find_first_not_of(kSpaces);
  if (first == std::string::npos) {
    return "";
  }
  const size_t last = text.find_last_not_of(kSpaces);
  return text.substr(first, last - first + 1);
}

std::string FirstNonEmpty(std::initializer_list<std::string> choices) {
  for (const std::string& choice : choices) {
    if (!choice.empty()) {
      return choice;
    }
  }
  return "";
}

std::string ReadLine(const std::string& path) {
  std::ifstream file(path);
  std::string line;
  std::getline(file, line);
  return Trim(line);
}

void FillRandom(void* data, size_t size) {
  std::random_device device;
  const uint64_t high_half = device();
  std::mt19937_64 generator((high_half << 32) | device());
  char* const bytes = static_cast<char*>(data);
  for (size_t i = 0; i < size; i += sizeof(uint64_t)) {
    const uint64_t number = generator();
    std::memcpy(bytes + i, &number, std::min(sizeof(number), size - i));
  }
}

}  // namespace verbs3
