// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "bench_source.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

#include "answer.h"
#include "protocol.h"
#include "range.h"
#include "s3_message.h"
#include "s3_operations.h"
#include "s3_url.h"
#include "scratch.h"
#include "source.h"
#include "util.h"

namespace verbs3 {
namespace {

// Raises the number to `minimum` if it is less.
void RaiseTo(std::atomic<size_t>& number, size_t minimum) {
  size_t current = number;
  while (current < minimum && !number.compare_exchange_weak(current, minimum)) {
  }
}

}  // namespace

BenchSource::BenchSource(const S3Url& url, const Setup& setup)
    : url_(url),
      capacity_(setup.capacity),
      object_size_(setup.object_size),
      seed_(setup.seed),
      clock_(setup.clock),
      counts_(setup.slot_count) {}

std::string BenchSource::PrefixOf(const S3Url& url, uint64_t seed) {
  return url.key + StrFormat("verbs3-bench-%016" PRIx64 "/", seed);
}

std::string BenchSource::KeyOf(size_t object) const {
  return prefix() + StrFormat("%06zu", object);
}

void BenchSource::StartPhase(Direction direction, double warmup_seconds,
                             double measured_seconds) {
  if (IsUpload()) {  // This is still the phase before.
    if (issued_ != Succeeded()) {
      throw Error(
          "not all uploads ended, so it isn't known which objects exist");
    }
    written_ = std::min<size_t>(issued_, capacity_);
  }
  if (direction == Direction::kDownload && written_ == 0) {
    throw Error(
        "there is nothing to read, because the phase before uploaded nothing");
  }
  direction_ = direction;
  in_use_ = IsUpload() ? capacity_ : written_;
  issued_ = 0;
  for (SlotCounts& slot : counts_) {
    slot.succeeded = 0;
    slot.measured = 0;
    slot.latencies.Clear();
  }
  start_time_ = clock_() + warmup_seconds;
  deadline_ = start_time_ + measured_seconds;
}

uint64_t BenchSource::Succeeded() const {
  uint64_t sum = 0;
  for (const SlotCounts& slot : counts_) {
    sum += slot.succeeded;
  }
  return sum;
}

PhaseCounts BenchSource::Counts() const {
  PhaseCounts counts;
  for (const SlotCounts& slot : counts_) {
    counts.requests += slot.measured;
    counts.latencies.Merge(slot.latencies);
  }
  counts.bytes = counts.requests * object_size_;
  counts.objects = std::min<size_t>(issued_, in_use_);
  return counts;
}

size_t BenchSource::unknown_versions() const {
  size_t sum = in_doubt_.size();
  for (const SlotCounts& slot : counts_) {
    sum += slot.without_version;
  }
  return sum;
}

void BenchSource::PutMark(char* data, size_t size, uint64_t mark) {
  std::memcpy(data, &mark, sizeof(mark));
  std::memcpy(data + size - sizeof(mark), &mark, sizeof(mark));
}

bool BenchSource::HasMark(const char* data, size_t size, uint64_t mark) {
  return std::memcmp(data, &mark, sizeof(mark)) == 0 &&
         std::memcmp(data + size - sizeof(mark), &mark, sizeof(mark)) == 0;
}

bool BenchSource::Next(Task& task, char* buffer) {
  if (clock_() >= deadline_) {
    return false;
  }
  // The same object can be in two requests at a time: if there are fewer of
  // them than requests in flight, or if one request takes as long as all others
  // together. That does no harm, because all uploads of an object have the same
  // marks.
  const size_t object = issued_++ % in_use_;
  if (IsUpload()) {
    RaiseTo(attempted_, object + 1);
  }
  task.request.method = IsUpload() ? "PUT" : "GET";
  task.request.bucket = url_.bucket;
  task.request.key = KeyOf(object);
  task.direction = direction_;
  task.size = object_size_;
  task.item = object;
  // Before a download the buffer has a mark that is certainly wrong.
  PutMark(buffer, object_size_, IsUpload() ? MarkOf(object) : ~MarkOf(object));
  return true;
}

void BenchSource::AttemptEnded(const Task& task, const S3Response& response) {
  // Every attempt counts, because each one can create a version of its own.
  if (!IsUpload()) {
    return;
  }
  const Answer answer = Classify(response);
  const std::string version = CreatedVersion(response);
  if (answer == Answer::kSuccess && version.empty()) {
    // This is what almost always happens, so it takes no lock.
    ++counts_[task.slot].without_version;
    return;
  }
  const std::lock_guard lock(mutex_);
  if (!version.empty()) {
    versions_.push_back({task.request.key, version});
  } else if (answer == Answer::kUnclear) {
    in_doubt_.push_back(task.item);
  }
}

FinishAction BenchSource::Finish(Task& task, const S3Response& response,
                                 char* buffer) {
  const double time = clock_();
  if (IsUpload() && !CreatedVersion(response).empty()) {
    throw Error("s3://" + url_.bucket +
                " keeps old versions of its objects, so the data of a "
                "benchmark would stay there after its objects are deleted. Use "
                "a bucket without versioning.");
  }
  const std::string problem = DataProblem(task, response, buffer);
  if (!problem.empty()) {
    throw Error(task.request.method + " " +
                FormatS3Url(url_.bucket, task.request.key) + ": " + problem);
  }
  SlotCounts& slot = counts_[task.slot];
  ++slot.succeeded;
  if (time >= start_time_ && time < deadline_) {
    ++slot.measured;
    slot.latencies.Add(response.seconds);
  }
  return FinishAction::kComplete;
}

std::string BenchSource::DataProblem(const Task& task,
                                     const S3Response& response,
                                     const char* buffer) const {
  const bool has_mark = HasMark(buffer, object_size_, MarkOf(task.item));
  if (IsUpload()) {
    return has_mark ? "" : "the data in the buffer changed during the upload";
  }
  const ObjectInfo object = {.size = object_size_, .etag = ""};
  const Transport transport =
      UsesRdma(task.request) ? Transport::kRdma : Transport::kTcp;
  return FirstNonEmpty(
      {WholeProblem(object, response, transport),
       has_mark ? "" : "reported success, but delivered the wrong data"});
}

}  // namespace verbs3
