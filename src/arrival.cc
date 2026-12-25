// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "arrival.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "util.h"

namespace verbs3 {
namespace {

// Returns a number that is different every time.
uint64_t RandomNumber() {
  uint64_t number = 0;
  FillRandom(&number, sizeof(number));
  return number;
}

// Returns a random number for the first request, and then the next number for
// every other one. Fresh random numbers would cost much more than the stamps of
// a small request.
uint64_t NextSeed() {
  static std::atomic<uint64_t> next = RandomNumber();
  return next++;
}

// Returns the stamp for this place in the buffer. With another seed, the same
// place gets another one. So a stamp that is left from an earlier request
// doesn't count for this one.
uint64_t StampAt(uint64_t seed, size_t position) {
  return SpreadBits(seed ^ position);
}

// Calls `visit(position, size)` for every stamp. The last one is at the very
// end. All have kStampSize bytes and none overlap: a shorter one would match
// real data by chance now and then. Only a smaller download can't have such a
// stamp, so it gets one that is as short as the download.
template <typename Visitor>
void ForEachStamp(size_t buffer_size, const Visitor& visit) {
  if (buffer_size < kStampSize) {
    visit(0, buffer_size);
    return;
  }
  for (size_t position = 0; position + 2 * kStampSize <= buffer_size;
       position += kStampDistance) {
    visit(position, kStampSize);
  }
  visit(buffer_size - kStampSize, kStampSize);
}

}  // namespace

uint64_t StampBuffer(char* buffer, size_t size) {
  const uint64_t seed = NextSeed();
  ForEachStamp(size, [&](size_t position, size_t stamp_size) {
    const uint64_t stamp = StampAt(seed, position);
    std::memcpy(buffer + position, &stamp, stamp_size);
  });
  return seed;
}

size_t UnchangedStamps(const char* buffer, size_t size, uint64_t seed) {
  size_t unchanged = 0;
  ForEachStamp(size, [&](size_t position, size_t stamp_size) {
    const uint64_t stamp = StampAt(seed, position);
    if (std::memcmp(buffer + position, &stamp, stamp_size) == 0) {
      ++unchanged;
    }
  });
  return unchanged;
}

}  // namespace verbs3
