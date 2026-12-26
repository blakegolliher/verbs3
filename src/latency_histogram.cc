// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "latency_histogram.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace verbs3 {

size_t LatencyHistogram::BucketOf(uint64_t nanoseconds) {
  if (nanoseconds < kSteps) {
    return nanoseconds;
  }
  const int highest_bit = 63 - std::countl_zero(nanoseconds);
  // Shifted by this, the number is from kSteps to 2 * kSteps - 1.
  const int shift = highest_bit - kStepBits;
  return static_cast<size_t>(shift) * kSteps + (nanoseconds >> shift);
}

double LatencyHistogram::MiddleOf(size_t bucket) {
  if (bucket < 2 * kSteps) {
    return static_cast<double>(bucket);
  }
  const uint64_t width = uint64_t{1} << (bucket / kSteps - 1);
  const uint64_t start = (kSteps + bucket % kSteps) * width;
  return static_cast<double>(start) + static_cast<double>(width) / 2;
}

void LatencyHistogram::Add(double seconds) {
  constexpr double kLargest =
      static_cast<double>((uint64_t{1} << kValueBits) - 1);
  const double nanoseconds = std::clamp(seconds * 1.0e9, 0.0, kLargest);
  ++buckets_[BucketOf(static_cast<uint64_t>(nanoseconds))];
  ++count_;
}

void LatencyHistogram::Merge(const LatencyHistogram& other) {
  for (size_t i = 0; i < buckets_.size(); ++i) {
    buckets_[i] += other.buckets_[i];
  }
  count_ += other.count_;
}

void LatencyHistogram::Clear() {
  std::fill(buckets_.begin(), buckets_.end(), 0);
  count_ = 0;
}

std::optional<double> LatencyHistogram::Percentile(double share) const {
  if (count_ == 0) {
    return std::nullopt;
  }
  const double exact_rank = std::ceil(share * static_cast<double>(count_));
  const uint64_t rank =
      std::clamp<uint64_t>(static_cast<uint64_t>(exact_rank), 1, count_);
  size_t bucket = 0;
  uint64_t passed = buckets_[0];
  while (passed < rank) {
    ++bucket;
    passed += buckets_[bucket];
  }
  return MiddleOf(bucket) / 1.0e9;
}

}  // namespace verbs3
