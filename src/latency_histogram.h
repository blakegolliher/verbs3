// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include <cstdint>
#include <optional>
#include <vector>

// The latencies of any number of requests, in 36 KiB. Each is kept as one of many ranges, which differs from it by less
// than half a percent. Keeping the numbers themselves would take gigabytes for an hour of small requests.
class LatencyHistogram {
public:
    LatencyHistogram() : buckets(BUCKETS) {}

    void add(double seconds);
    void add(const LatencyHistogram& other);
    void clear();

    uint64_t count() const { return total; }
    // The nearest rank: the smallest latency that at least this share of the requests didn't exceed, in seconds.
    // Nothing if there were no requests.
    std::optional<double> percentile(double share) const;

private:
    // Latencies in nanoseconds. The first 128 have a bucket each. After that, 128 equal buckets cover the range from each
    // power of two to the next one. Everything from 73 minutes on is in the last bucket.
    static constexpr int STEP_BITS = 7, VALUE_BITS = 42;
    static constexpr uint64_t STEPS = 1 << STEP_BITS;
    static constexpr uint64_t BUCKETS = (VALUE_BITS - STEP_BITS + 1) * STEPS;

    static uint64_t bucketOf(uint64_t nanoseconds);
    static double middleOf(uint64_t bucket); // in nanoseconds

    std::vector<uint64_t> buckets;
    uint64_t total = 0;
};
