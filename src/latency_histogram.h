// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_LATENCY_HISTOGRAM_H_
#define VERBS3_LATENCY_HISTOGRAM_H_

#include <cstdint>
#include <optional>
#include <vector>

namespace verbs3 {

// The latencies of any number of requests, in 36 KiB. Each is kept as one of
// many ranges, which differs from it by less than half a percent. Keeping the
// numbers themselves would take gigabytes for an hour of small requests.
class LatencyHistogram {
 public:
  LatencyHistogram() : buckets_(kBuckets) {}

  void Add(double seconds);
  void Add(const LatencyHistogram& other);
  void Clear();

  uint64_t count() const { return total_; }
  // The nearest rank: the smallest latency that at least this share of the
  // requests didn't exceed, in seconds. Nothing if there were no requests.
  std::optional<double> Percentile(double share) const;

 private:
  // Latencies in nanoseconds. The first 128 have a bucket each. After that, 128
  // equal buckets cover the range from each power of two to the next one.
  // Everything from 73 minutes on is in the last bucket.
  static constexpr int kStepBits = 7, kValueBits = 42;
  static constexpr uint64_t kSteps = 1 << kStepBits;
  static constexpr uint64_t kBuckets = (kValueBits - kStepBits + 1) * kSteps;

  static uint64_t BucketOf(uint64_t nanoseconds);
  static double MiddleOf(uint64_t bucket);  // in nanoseconds

  std::vector<uint64_t> buckets_;
  uint64_t total_ = 0;
};

}  // namespace verbs3

#endif  // VERBS3_LATENCY_HISTOGRAM_H_
