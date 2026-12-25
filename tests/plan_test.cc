// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// One plan decides about parts, requests and memory, and what the engine then
// allocates is what was planned.  W14.01-W14.03
#include "plan.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "buffer.h"
#include "engine.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/locked_memory.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

constexpr uint64_t kKib = 1024;
constexpr uint64_t kMib = 1024 * kKib;
constexpr uint64_t kGib = 1024 * kMib;
constexpr uint64_t kPart = 128 * kMib;
constexpr uint64_t kPage = 4 * kKib;
constexpr MemoryLimits kPlenty = {1024 * kGib, UINT64_MAX};

// ---- Parts ----

TEST(PartsAreCountedAtEveryBoundary) {
  const struct {
    uint64_t file, parts;
  } cases[] = {{0, 1},
               {1, 1},
               {kPage - 1, 1},
               {kPage, 1},
               {kPage + 1, 1},
               {kPart - 1, 1},
               {kPart, 1},
               {kPart + 1, 2},
               {2 * kPart, 2},
               {9999 * kPart, 9999},
               {10000 * kPart, 10000}};
  for (const auto& c : cases) {
    EXPECT_EQ(PartSizeFor(kPart, c.file), kPart);
    EXPECT_EQ(PartCount(c.file, kPart), c.parts);
  }
}

TEST(PartsGrowWhereS3AllowsNoMoreOfThem) {
  const uint64_t limit = 10000 * kPart;
  for (const uint64_t file : {limit + 1, limit + kPart, 7 * limit}) {
    const uint64_t part = PartSizeFor(kPart, file);
    EXPECT(part > kPart);
    EXPECT_EQ(part % kMib, 0u);
    EXPECT(PartCount(file, part) <= 10000);
    EXPECT(PartCount(file, part - kMib) > 10000);  // not larger than needed
  }
  EXPECT_EQ(PartSizeFor(kPart, limit + 1), kPart + kMib);
}

TEST(PartsNeverExceedWhatATokenCanDescribe) {
  const uint64_t largest = 10000 * kMaxTokenBytes;
  EXPECT_EQ(PartSizeFor(kPart, largest), kMaxTokenBytes);
  EXPECT_EQ(PartCount(largest, kMaxTokenBytes), 10000u);
  for (const uint64_t file : {largest + 1, UINT64_MAX - 1, UINT64_MAX}) {
    EXPECT_ERROR(PartSizeFor(kPart, file), "too large");
  }
  EXPECT_EQ(PartSizeFor(kMaxTokenBytes, 1), kMaxTokenBytes);
  for (const uint64_t wanted : {kMaxTokenBytes + 1, UINT64_MAX}) {
    EXPECT_ERROR(PartSizeFor(wanted, 1), "--part-size");
  }
}

TEST(PartsAreWholeDiskBlocks) {
  EXPECT_EQ(PartSizeFor(5 * kMib + 1, kGib), 5 * kMib + kPage);
  EXPECT_EQ(PartSizeFor(1, 1), kPage);
}

// ---- Requests and buffers ----

Job MakeJob(uint64_t request_size, uint64_t requests = UINT64_MAX) {
  Job job;
  job.request_size = request_size;
  job.requests = requests;
  return job;
}

std::string Shape(const BufferPlan& plan) {
  return std::to_string(plan.threads) + "x" + std::to_string(plan.concurrency);
}

std::string Shape(const Job& job, const MemoryLimits& limits) {
  return Shape(PlanBuffers(job, limits));
}

TEST(WithoutLimitsTheRequestSizeDecides) {
  EXPECT_EQ(Shape(MakeJob(4 * kKib), kPlenty), "8x32");
  EXPECT_EQ(Shape(MakeJob(16 * kMib), kPlenty), "8x32");
  EXPECT_EQ(Shape(MakeJob(32 * kMib), kPlenty), "8x16");
  EXPECT_EQ(Shape(MakeJob(kPart), kPlenty), "8x8");
  EXPECT_EQ(Shape(MakeJob(kMaxTokenBytes), kPlenty), "8x8");
  EXPECT_EQ(PlanBuffers(MakeJob(kPart), kPlenty).limit, "");
}

TEST(SmallJobsGetFewerBuffers) {
  const struct {
    uint64_t requests;
    const char* shape;
  } cases[] = {{0, "1x1"},  {1, "1x1"},  {7, "7x1"},  {8, "8x1"},
               {9, "8x2"},  {15, "8x2"}, {16, "8x2"}, {17, "8x3"},
               {63, "8x8"}, {64, "8x8"}, {65, "8x8"}};
  for (const auto& c : cases) {
    EXPECT_EQ(Shape(MakeJob(kPart, c.requests), kPlenty), c.shape);
  }
}

// Every thread has as many buffers as the others. So some can stay unused, but
// fewer than there are threads.
TEST(WhatTheUserChoseIsAMaximumForSmallJobs) {
  const struct {
    uint64_t requests;
    int threads;
    int concurrency;
    const char* shape;
    uint64_t mib;
  } cases[] = {{8, 0, 0, "8x1", 1024},   {9, 0, 0, "8x2", 2048},
               {1, 2, 1000, "1x1", 128}, {2, 2, 1000, "2x1", 256},
               {3, 2, 1000, "2x2", 512}, {4, 2, 1000, "2x2", 512},
               {5, 2, 1000, "2x3", 768}, {5, 2, 2, "2x2", 512},
               {5, 1000, 9, "5x1", 640}, {9, 3, 3, "3x3", 1152},
               {9, 0, 1, "8x1", 1024},   {9, 4, 0, "4x3", 1536}};
  for (const auto& c : cases) {
    Job job = MakeJob(kPart, c.requests);
    job.threads = c.threads;
    job.concurrency = c.concurrency;
    const BufferPlan plan = PlanBuffers(job, kPlenty);
    EXPECT_EQ(Shape(plan), c.shape);
    EXPECT_EQ(plan.Bytes(), c.mib * kMib);
    EXPECT_EQ(plan.limit, "");  // It isn't the memory that is short.
  }
}

TEST(BuffersAreWholeHugePages) {
  const struct {
    uint64_t request, buffer;
  } cases[] = {{0, 2 * kMib},
               {1, 2 * kMib},
               {2 * kMib - 1, 2 * kMib},
               {2 * kMib, 2 * kMib},
               {2 * kMib + 1, 4 * kMib},
               {kMaxTokenBytes, 4 * kGib}};
  for (const auto& c : cases) {
    const BufferPlan plan = PlanBuffers(MakeJob(c.request, 3), kPlenty);
    EXPECT_EQ(plan.BufferSize(), c.buffer);
    EXPECT_EQ(plan.Bytes(), 3 * c.buffer);
  }
  for (const uint64_t request : {kMaxTokenBytes + 1, UINT64_MAX}) {
    EXPECT_ERROR(PlanBuffers(MakeJob(request, 3), kPlenty), "request");
  }
}

TEST(AutomaticPlansShrinkToTheLockedMemory) {
  Job job = MakeJob(4 * kKib);
  job.registrations = 1;
  // One buffer per thread stays free, for the one that replaces a failed one.
  EXPECT_EQ(Shape(job, {kGib, 8 * kMib}), "1x2");
  EXPECT_EQ(Shape(job, {kGib, 3 * kMib}), "1x1");
  EXPECT_EQ(Shape(job, {1024 * kGib, 64 * kMib}), "8x2");
  EXPECT(PlanBuffers(job, {kGib, 8 * kMib}).limit.find("ulimit -l") !=
         std::string::npos);
  job.registrations = 2;  // every NIC locks the memory once more
  EXPECT_EQ(Shape(job, {kGib, 13 * kMib}), "1x2");
  EXPECT_EQ(Shape(job, {kGib, 5 * kMib}), "1x1");
  job.registrations = 0;  // TCP needs no locked memory
  EXPECT_EQ(Shape(job, {1024 * kGib, 0}), "8x32");
}

TEST(AutomaticPlansUseHalfOfTheMemory) {
  const Job job = MakeJob(kPart);
  EXPECT_EQ(Shape(job, {16 * kGib, UINT64_MAX}), "8x8");
  EXPECT_EQ(Shape(job, {8 * kGib, UINT64_MAX}), "8x4");
  EXPECT_EQ(Shape(job, {kGib, UINT64_MAX}), "3x1");
  EXPECT_EQ(Shape(job, {150 * kMib, UINT64_MAX}), "1x1");
  EXPECT(PlanBuffers(job, {8 * kGib, UINT64_MAX}).limit.find("memory") !=
         std::string::npos);
}

TEST(WhatTheUserChoseIsKeptOrRefused) {
  Job job = MakeJob(4 * kKib);
  job.registrations = 1;
  job.threads = 2;
  const MemoryLimits tight = {kGib, 8 * kMib};
  EXPECT_EQ(Shape(job, tight), "2x1");
  job.threads = 3;
  EXPECT_EQ(Shape(job, tight), "3x1");
  job.threads = 4;  // the queues of the NIC need a little too
  EXPECT_ERROR(PlanBuffers(job, tight), "ulimit -l");
  job.threads = 1;
  job.concurrency = 3;
  EXPECT_EQ(Shape(job, tight), "1x3");
  job.concurrency = 4;
  EXPECT_ERROR(PlanBuffers(job, tight),
               "need 8.0 MiB of locked memory, and 64.0 KiB for queues, "
               "but `ulimit -l` allows only 8.0 MiB");
  job.threads = 0;  // then only the threads give way
  job.concurrency = 2;
  EXPECT_EQ(Shape(job, tight), "1x2");
  job.concurrency = 128;
  EXPECT_ERROR(PlanBuffers(job, tight), "ulimit -l");
  job.registrations = 0;
  EXPECT_EQ(Shape(job, tight), "3x128");
  job.concurrency = 1024;
  EXPECT_ERROR(PlanBuffers(job, tight), "of memory is available");
}

TEST(NothingFitsIntoNoMemory) {
  Job job = MakeJob(1);
  EXPECT_ERROR(PlanBuffers(job, {0, UINT64_MAX}), "of memory is available");
  EXPECT_ERROR(PlanBuffers(job, {2 * kMib, UINT64_MAX}), "is available");
  job.registrations = 1;
  EXPECT_ERROR(PlanBuffers(job, {kGib, 0}), "ulimit -l");
  EXPECT_ERROR(PlanBuffers(job, {kGib, 2 * kMib}), "ulimit -l");
}

// What must be true of every plan, for many jobs and limits.
TEST(PlansKeepEveryLimit) {
  size_t plans = 0;
  size_t refusals = 0;
  const auto check = [&](const Job& job, const MemoryLimits& limits) {
    BufferPlan plan;
    const std::string error =
        testing::ErrorOf([&] { plan = PlanBuffers(job, limits); });
    Job least = job;
    least.requests = 1;
    if (!error.empty()) {
      ++refusals;
      // Only what the user asked for, or a single buffer, can be too much.
      const bool automatic = job.threads == 0 && job.concurrency == 0;
      if (automatic &&
          testing::ErrorOf([&] { PlanBuffers(least, limits); }).empty()) {
        EXPECT_EQ(error, "a smaller plan is possible");
      }
      return;
    }
    ++plans;
    const uint64_t requests = std::max<uint64_t>(1, job.requests);
    const uint64_t locked = plan.slots() *
                            TransferBuffer::RegisteredBytes(plan.BufferSize()) *
                            job.registrations;
    bool ok = plan.Bytes() <= limits.available / 10 * 9 &&
              locked <= limits.lockable && plan.threads >= 1 &&
              plan.concurrency >= 1 &&
              static_cast<uint64_t>(plan.threads) <= requests &&
              // This many buffers can stay unused, and no more.
              plan.slots() - std::min<uint64_t>(plan.slots(), requests) <
                  static_cast<uint64_t>(plan.threads);
    if (job.threads != 0) {
      ok &= static_cast<uint64_t>(plan.threads) ==
            std::min(static_cast<uint64_t>(job.threads), requests);
    }
    if (job.concurrency != 0) {
      const uint64_t useful =
          (requests - 1) / static_cast<uint64_t>(plan.threads) + 1;
      ok &= static_cast<uint64_t>(plan.concurrency) ==
            std::min(static_cast<uint64_t>(job.concurrency), useful);
    }
    if (!ok) {
      EXPECT_EQ(Shape(plan), "a plan within the limits");
    }
  };
  for (const int threads : {0, 1, 2, 7, 1024}) {
    for (const int concurrency : {0, 1, 5, 1024}) {
      for (const uint64_t size :
           {uint64_t{0}, kPage, 3 * kMib, kPart, uint64_t{kMaxTokenBytes}}) {
        for (const uint64_t requests :
             {uint64_t{0}, uint64_t{1}, uint64_t{9}, UINT64_MAX}) {
          for (const size_t nics : {0u, 1u, 2u, 9u}) {
            for (const uint64_t available : {kMib, 3 * kMib, kGib, 99 * kGib}) {
              for (const uint64_t lockable :
                   {uint64_t{0}, 8 * kMib, 3 * kGib, UINT64_MAX}) {
                check({size, requests, threads, concurrency, nics},
                      {available, lockable});
              }
            }
          }
        }
      }
    }
  }
  EXPECT(plans > 1000);
  EXPECT(refusals > 1000);
}

// ---- The plan and what really happens ----

TEST(ThePlannedBuffersCanBeLocked) {
  DropLockPrivilege();
  SetLockLimit(8 * kMib);
  Job job = MakeJob(4 * kKib);
  job.threads = 2;
  job.registrations = 1;
  const BufferPlan plan = PlanBuffers(job, CurrentMemoryLimits());
  EXPECT(plan.slots() >= 2);
  EXPECT(plan.slots() <= 4);
  std::vector<std::unique_ptr<Mapping>> buffers;
  const auto lock_one_more = [&] {
    buffers.push_back(std::make_unique<Mapping>(plan.BufferSize()));
    return TryToLock(buffers.back()->data(), plan.BufferSize());
  };
  for (size_t i = 0; i < plan.slots(); ++i) {
    EXPECT(lock_one_more());
  }
  while (buffers.size() < 4) {
    EXPECT(lock_one_more());
  }
  EXPECT(!lock_one_more());  // the limit is real
}

// Uploads and downloads whose first attempts all fail.
class FailingJob : public Source {
 public:
  static constexpr size_t kObjects = 60;

  explicit FailingJob(Transfer transfer) : transfer_(transfer) {}

  bool Next(Task& task, char* buffer) override {
    const size_t i = next_++;
    if (i >= kObjects) {
      return false;
    }
    task.req.method = transfer_ == Transfer::kUpload ? "PUT" : "GET";
    task.req.bucket = "bucket";
    task.req.key = std::to_string(i);
    task.transfer = transfer_;
    task.len = 4096;
    if (transfer_ == Transfer::kUpload) {
      memset(buffer, 'x', task.len);
    }
    return true;
  }
  FinishAction Finish(Task&, const S3Response&, char*) override {
    ++finished_;
    return FinishAction::kComplete;
  }
  bool IsComplete() const override { return finished_ == kObjects; }

 private:
  const Transfer transfer_;
  std::atomic<size_t> next_{0};
  std::atomic<size_t> finished_{0};
};

void RunFailingJobs(uint64_t planned_limit, uint64_t real_limit) {
  std::mutex mutex;
  std::map<std::string, int> attempts;
  FakeNic nic;
  nic.lock_limit = real_limit;
  FakeStore store(&nic);
  store.set_faults([&](const StoreRequest& request) {
    const std::lock_guard lock(mutex);
    Fault fault;
    if (++attempts[request.method + request.key] == 1) {
      fault.reply = StoreReply{503, {}, "", {}};
    }
    return fault;
  });
  Job job = MakeJob(4096);
  job.threads = 3;
  job.registrations = 1;
  EngineConfig config;
  config.buffers = PlanBuffers(job, {kGib, planned_limit});
  config.retry_delay = [](int) { return 0.001; };
  const S3Config s3 = store.Config();
  Engine engine(s3, config, &nic);
  EXPECT_EQ(engine.slots(), config.buffers.slots());
  for (const Transfer transfer : {Transfer::kUpload, Transfer::kDownload}) {
    FailingJob source(transfer);
    EXPECT(engine.Run(source).retries.requests > 0);
  }
}

TEST(ReplacingFailedBuffersStaysWithinThePlan) {
  // 9 buffers: 6 are used, and each of the 3 threads can replace one.
  constexpr uint64_t kLimit = 19 * kMib;
  RunFailingJobs(kLimit, kLimit);
  // The control: with the last 3 missing, a retry finds no memory.
  EXPECT_ERROR(RunFailingJobs(kLimit, 12 * kMib), "locked");
}

}  // namespace
}  // namespace verbs3
