// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_LATENCY_HISTOGRAM_H_
#define VERBS3_LATENCY_HISTOGRAM_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace verbs3 {

// Holds the latencies of any number of requests in 36 KiB. It only counts how
// many there are in each of many small ranges. So a result can differ from the
// exact one, but by less than half a percent. Keeping the latencies themselves
// would take gigabytes for an hour of small requests.
class LatencyHistogram {
 public:
  LatencyHistogram() : buckets_(kBucketCount) {}
  LatencyHistogram(const LatencyHistogram&) = default;
  LatencyHistogram& operator=(const LatencyHistogram&) = default;

  // Adds the latency of one request.
  void Add(double seconds);
  // Adds all latencies of another histogram.
  void Merge(const LatencyHistogram& other);
  // Removes all latencies.
  void Clear();

  // Returns how many latencies there are.
  uint64_t count() const { return count_; }
  // Returns the nearest rank: the smallest latency that at least this share of
  // the requests didn't exceed, in seconds. Returns nothing if there were no
  // requests.
  std::optional<double> Percentile(double share) const;

 private:
  // Latencies in nanoseconds. The first 128 have a bucket each. After that, 128
  // equal buckets cover the range from each power of two to the next one.
  // Everything from 73 minutes on is in the last bucket.
  static constexpr int kStepBits = 7;
  static constexpr int kValueBits = 42;
  static constexpr uint64_t kSteps = 1 << kStepBits;
  static constexpr size_t kBucketCount = (kValueBits - kStepBits + 1) * kSteps;

  // Returns the index of the bucket for a latency.
  static size_t BucketOf(uint64_t nanoseconds);
  // Returns the middle of the range, in nanoseconds.
  static double MiddleOf(size_t bucket);

  std::vector<uint64_t> buckets_;
  uint64_t count_ = 0;
};

}  // namespace verbs3

#endif  // VERBS3_LATENCY_HISTOGRAM_H_
