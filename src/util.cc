// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "util.h"

#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cstdarg>
#include <cstring>
#include <fstream>
#include <random>
#include <system_error>

namespace verbs3 {

void ThrowSystemError(int error, const std::string& what) {
  throw Error(what + ": " + std::generic_category().message(error));
}

std::string StrFormat(const char* fmt, ...) {
  va_list ap, ap2;
  va_start(ap, fmt);
  va_copy(ap2, ap);
  const int n = vsnprintf(nullptr, 0, fmt, ap);
  va_end(ap);
  std::string s(static_cast<size_t>(std::max(n, 0)), '\0');
  vsnprintf(s.data(), s.size() + 1, fmt, ap2);
  va_end(ap2);
  return s;
}

std::string HumanBytes(uint64_t n) {
  static const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB"};
  double v = static_cast<double>(n);
  int u = 0;
  while (v >= 1024 && u < 5) {
    v /= 1024;
    u++;
  }
  return u ? StrFormat("%.1f %s", v, units[u])
           : StrFormat("%llu B", static_cast<unsigned long long>(n));
}

std::optional<uint64_t> ParseByteCount(std::string_view s) {
  uint64_t n = 0;
  const char* const end = s.data() + s.size();
  // takes no sign and no spaces
  const auto [stop, error] = std::from_chars(s.data(), end, n);
  if (error != std::errc() || stop != end) {
    return {};
  }
  return n;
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

std::string ToLower(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

std::string Trim(const std::string& s) {
  const size_t b = s.find_first_not_of(" \t\r\n");
  return b == s.npos ? "" : s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

std::string FirstNonEmpty(std::initializer_list<std::string> choices) {
  for (const std::string& s : choices) {
    if (!s.empty()) {
      return s;
    }
  }
  return "";
}

std::string ReadLine(const std::string& path) {
  std::ifstream f(path);
  std::string line;
  std::getline(f, line);
  return Trim(line);
}

void FillRandom(void* buf, size_t len) {
  std::random_device rd;
  std::mt19937_64 rng((static_cast<uint64_t>(rd()) << 32) | rd());
  auto* p = static_cast<unsigned char*>(buf);
  for (size_t i = 0; i < len; i += 8) {
    const uint64_t v = rng();
    memcpy(p + i, &v, std::min<size_t>(8, len - i));
  }
}

}  // namespace verbs3
