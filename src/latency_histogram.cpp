// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "latency_histogram.h"

#include <algorithm>
#include <bit>
#include <cmath>

namespace verbs3 {

uint64_t LatencyHistogram::BucketOf(uint64_t nanoseconds)
{
    if(nanoseconds < kSteps)
        return nanoseconds;
    const int shift = int(std::bit_width(nanoseconds)) - 1 - kStepBits; // leaves kSteps to 2 * kSteps - 1
    return uint64_t(shift) * kSteps + (nanoseconds >> shift);
}

double LatencyHistogram::MiddleOf(uint64_t bucket)
{
    if(bucket < 2 * kSteps)
        return double(bucket);
    const uint64_t shift = bucket / kSteps - 1, width = uint64_t(1) << shift;
    return double((kSteps + bucket % kSteps) * width) + double(width) / 2;
}

void LatencyHistogram::Add(double seconds)
{
    static constexpr double kLargest = double((uint64_t(1) << kValueBits) - 1);
    buckets_[BucketOf(uint64_t(std::clamp(seconds * 1e9, 0.0, kLargest)))]++;
    total_++;
}

void LatencyHistogram::Add(const LatencyHistogram& other)
{
    for(size_t i = 0; i < buckets_.size(); i++)
        buckets_[i] += other.buckets_[i];
    total_ += other.total_;
}

void LatencyHistogram::Clear()
{
    std::fill(buckets_.begin(), buckets_.end(), 0);
    total_ = 0;
}

std::optional<double> LatencyHistogram::Percentile(double share) const
{
    if(total_ == 0)
        return std::nullopt;
    const uint64_t rank = std::clamp<uint64_t>(uint64_t(std::ceil(share * double(total_))), 1, total_);
    uint64_t bucket = 0;
    for(uint64_t passed = buckets_[0]; passed < rank; passed += buckets_[bucket])
        bucket++;
    return MiddleOf(bucket) / 1e9;
}

} // namespace verbs3
