// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "latency_histogram.h"

#include <algorithm>
#include <bit>
#include <cmath>

namespace verbs3 {

uint64_t LatencyHistogram::BucketOf(uint64_t nanoseconds) {
  if (nanoseconds < kSteps) {
    return nanoseconds;
  }
  // Shifted by this, the number is from kSteps to 2 * kSteps - 1
  const int shift =
      static_cast<int>(std::bit_width(nanoseconds)) - 1 - kStepBits;
  return static_cast<uint64_t>(shift) * kSteps + (nanoseconds >> shift);
}

double LatencyHistogram::MiddleOf(uint64_t bucket) {
  if (bucket < 2 * kSteps) {
    return static_cast<double>(bucket);
  }
  const uint64_t shift = bucket / kSteps - 1, width = uint64_t{1} << shift;
  return static_cast<double>((kSteps + bucket % kSteps) * width) +
         static_cast<double>(width) / 2;
}

void LatencyHistogram::Add(double seconds) {
  static constexpr double kLargest =
      static_cast<double>((uint64_t{1} << kValueBits) - 1);
  buckets_[BucketOf(
      static_cast<uint64_t>(std::clamp(seconds * 1e9, 0.0, kLargest)))]++;
  total_++;
}

void LatencyHistogram::Add(const LatencyHistogram& other) {
  for (size_t i = 0; i < buckets_.size(); i++) {
    buckets_[i] += other.buckets_[i];
  }
  total_ += other.total_;
}

void LatencyHistogram::Clear() {
  std::fill(buckets_.begin(), buckets_.end(), 0);
  total_ = 0;
}

std::optional<double> LatencyHistogram::Percentile(double share) const {
  if (total_ == 0) {
    return std::nullopt;
  }
  const uint64_t rank = std::clamp<uint64_t>(
      static_cast<uint64_t>(std::ceil(share * static_cast<double>(total_))), 1,
      total_);
  uint64_t bucket = 0;
  for (uint64_t passed = buckets_[0]; passed < rank;
       passed += buckets_[bucket]) {
    bucket++;
  }
  return MiddleOf(bucket) / 1e9;
}

}  // namespace verbs3
