// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "arrival.h"

#include <atomic>
#include <cstring>

#include "util.h"

namespace verbs3 {

// Random when the program starts, then another number for every request. Fresh random numbers would cost much more
// than the stamps of a small request.
static uint64_t NextSeed()
{
    static std::atomic<uint64_t> next = [] {
        uint64_t start;
        FillRandom(&start, sizeof(start));
        return start;
    }();
    return next++;
}

// Differs for every request and position, so a retry uses other stamps.
static uint64_t StampAt(uint64_t seed, size_t i) { return (seed ^ i) * 0x9E3779B97F4A7C15ull; }

// Calls f(position, length) for every stamp. The last one is at the very end. All have 8 bytes and none overlap: a
// shorter one would match real data by chance now and then. Only a download of less than 8 bytes can't have that.
template<typename F> static void EachStamp(size_t len, F f)
{
    if(len < 8)
        return f(0, len);
    for(size_t i = 0; i + 16 <= len; i += kStampDistance)
        f(i, 8);
    f(len - 8, 8);
}

uint64_t StampBuffer(char* buf, size_t len)
{
    const uint64_t seed = NextSeed();
    EachStamp(len, [&](size_t at, size_t n) {
        const uint64_t v = StampAt(seed, at);
        memcpy(buf + at, &v, n);
    });
    return seed;
}

size_t UnchangedStamps(const char* buf, size_t len, uint64_t seed)
{
    size_t unchanged = 0;
    EachStamp(len, [&](size_t at, size_t n) {
        const uint64_t v = StampAt(seed, at);
        if(memcmp(buf + at, &v, n) == 0)
            unchanged++;
    });
    return unchanged;
}

} // namespace verbs3
