// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "latency_histogram.h"

#include <algorithm>
#include <bit>
#include <cmath>

uint64_t LatencyHistogram::bucketOf(uint64_t nanoseconds)
{
    if(nanoseconds < STEPS)
        return nanoseconds;
    const int shift = int(std::bit_width(nanoseconds)) - 1 - STEP_BITS; // leaves STEPS to 2 * STEPS - 1
    return uint64_t(shift) * STEPS + (nanoseconds >> shift);
}

double LatencyHistogram::middleOf(uint64_t bucket)
{
    if(bucket < 2 * STEPS)
        return double(bucket);
    const uint64_t shift = bucket / STEPS - 1, width = uint64_t(1) << shift;
    return double((STEPS + bucket % STEPS) * width) + double(width) / 2;
}

void LatencyHistogram::add(double seconds)
{
    static constexpr double LARGEST = double((uint64_t(1) << VALUE_BITS) - 1);
    buckets[bucketOf(uint64_t(std::clamp(seconds * 1e9, 0.0, LARGEST)))]++;
    total++;
}

void LatencyHistogram::add(const LatencyHistogram& other)
{
    for(size_t i = 0; i < buckets.size(); i++)
        buckets[i] += other.buckets[i];
    total += other.total;
}

void LatencyHistogram::clear()
{
    std::fill(buckets.begin(), buckets.end(), 0);
    total = 0;
}

std::optional<double> LatencyHistogram::percentile(double share) const
{
    if(total == 0)
        return std::nullopt;
    const uint64_t rank = std::clamp<uint64_t>(uint64_t(std::ceil(share * double(total))), 1, total);
    uint64_t bucket = 0;
    for(uint64_t passed = buckets[0]; passed < rank; passed += buckets[bucket])
        bucket++;
    return middleOf(bucket) / 1e9;
}
