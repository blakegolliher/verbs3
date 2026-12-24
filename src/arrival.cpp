// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "arrival.h"

#include <algorithm>
#include <cstring>

#include "util.h"

// Differs for every request and position, so a retry uses other stamps.
static uint64_t stampAt(uint64_t seed, size_t i) { return (seed ^ i) * 0x9E3779B97F4A7C15ull; }

// Calls f(position, length) for the start of every block and for the very end. All stamps have 8 bytes and
// none overlap: a shorter one would match real data by chance now and then. Only a download of less than 8
// bytes can't have that.
template<typename F> static void eachStamp(size_t len, F f)
{
    if(len < 8)
        return f(0, len);
    for(size_t i = 0; i + 16 <= len; i += STAMP_DISTANCE)
        f(i, 8);
    f(len - 8, 8);
}

uint64_t stampBuffer(char* buf, size_t len)
{
    uint64_t seed;
    fillRandom(&seed, sizeof(seed));
    eachStamp(len, [&](size_t at, size_t n) {
        const uint64_t v = stampAt(seed, at);
        memcpy(buf + at, &v, n);
    });
    return seed;
}

size_t missingBlocks(const char* buf, size_t len, uint64_t seed)
{
    size_t missing = 0;
    eachStamp(len, [&](size_t at, size_t n) {
        const uint64_t v = stampAt(seed, at);
        missing += memcmp(buf + at, &v, n) == 0;
    });
    return missing;
}
