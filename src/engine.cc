// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "engine.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "cancel.h"
#include "io_pool.h"
#include "plan.h"
#include "progress.h"
#include "protocol.h"
#include "rdma.h"
#include "run_stats.h"
#include "s3_config.h"
#include "s3_message.h"
#include "source.h"
#include "thread.h"
#include "util.h"
#include "worker.h"

namespace verbs3 {
namespace {

constexpr double kNoDeadline = std::numeric_limits<double>::infinity();

// How often the calling thread looks at the workers.
constexpr auto kPollInterval = std::chrono::milliseconds(2);

// Measured on one NVMe drive: 8 to 32 threads read at full speed, 64 at little
// more than half of it.
constexpr size_t kMinIoThreads = 4;
constexpr size_t kMaxIoThreads = 16;

// Has one request without a payload for each slot.
class ConnectionSource : public Source {
 public:
  ConnectionSource(const std::string& bucket, size_t slot_count)
      : bucket_(bucket), started_(slot_count) {}
  ConnectionSource(const ConnectionSource&) = delete;
  ConnectionSource& operator=(const ConnectionSource&) = delete;

  bool UsesBuffers() const override { return false; }

  bool Next(Task& task, char* /*buffer*/) override {
    if (started_[task.slot].exchange(true)) {
      return false;
    }
    task.request.method = "HEAD";
    task.request.bucket = bucket_;
    // Runs open what is missing, so more isn't worth it.
    task.max_attempts = 2;
    return true;
  }

  // Accepts that the user may not ask for the bucket: the connection is open.
  bool Tolerate(const Task& /*task*/, const S3Response& response,
                const std::string& /*problem*/) override {
    return response.status == kHttpForbidden;
  }

 private:
  const std::string bucket_;
  // Whether a slot had its request, by its index. Each belongs to one thread,
  // but the flags of a std::vector<bool> would share bytes.
  std::vector<std::atomic<bool>> started_;
};

void JoinAll(std::vector<std::jthread>& threads) {
  for (std::jthread& thread : threads) {
    thread.join();
  }
}

// Returns how long a server may take for one request by RDMA. Its answer comes
// only after the data, and it may be busy with the data of all other slots. So
// this is a minute more than it needs for all of it at 100 MB/s.
int RdmaPatienceSeconds(const BufferPlan& plan) {
  constexpr uint64_t kBytesPerSecond = 100'000'000;
  const uint64_t all = uint64_t{plan.slots()} * plan.BufferSize();
  return static_cast<int>(60 + all / kBytesPerSecond);
}

}  // namespace

// ---- Setting up -------------------------------------------------------------

Engine::Engine(const S3Config* s3, const EngineConfig& config, Rdma* rdma)
    : s3_(s3),
      config_(config),
      rdma_(rdma),
      transport_(rdma != nullptr ? Transport::kRdma : Transport::kTcp) {
  const BufferPlan& plan = config_.buffer_plan;
  WorkerConfig worker_config;
  worker_config.s3 = s3_;
  worker_config.rdma = rdma_;
  worker_config.run = &run_;
  worker_config.buffer_size = plan.BufferSize();
  worker_config.rdma_patience_seconds = RdmaPatienceSeconds(plan);
  worker_config.retry_delay = config_.retry_delay;
  const size_t slots_per_worker = static_cast<size_t>(plan.concurrency);
  for (size_t first_slot = 0; first_slot < plan.slots();
       first_slot += slots_per_worker) {
    workers_.push_back(
        std::make_unique<Worker>(worker_config, first_slot, slots_per_worker));
  }
  // Faulting the pages in is most of the cost of registering them, so that
  // happens in parallel.
  ForEachWorker([](Worker& worker) { worker.PrepareSlots(); });
  io_pool_ = std::make_unique<IoPool>(
      s3_, std::clamp(slots(), kMinIoThreads, kMaxIoThreads),
      &run_.stop_flag());
}

std::vector<std::jthread> Engine::StartThreads(
    const std::function<void(Worker&)>& function) {
  std::vector<std::jthread> threads;
  run_.Contain([&] {
    threads.reserve(workers_.size());
    for (const auto& owned_worker : workers_) {
      Worker* const worker = owned_worker.get();
      threads.push_back(StartThread([this, worker, function] {
        run_.Contain([&] { function(*worker); });
      }));
    }
  });
  return threads;
}

void Engine::ForEachWorker(const std::function<void(Worker&)>& function) {
  std::vector<std::jthread> threads = StartThreads(function);
  JoinAll(threads);
  run_.ThrowFailure();
}

void Engine::OpenConnections(const std::string& bucket) {
  ConnectionSource source(bucket, slots());
  Run(source);
}

void Engine::FillBuffersWithRandomData() {
  ForEachWorker([](Worker& worker) { worker.FillBuffersWithRandomData(); });
}

void Engine::SetTransport(Transport transport) {
  if (transport == Transport::kRdma && rdma_ == nullptr) {
    throw Error("the engine has no RDMA: its buffers are not registered");
  }
  transport_ = transport;
}

bool Engine::HasHugePages() const {
  return std::all_of(workers_.begin(), workers_.end(),
                     [](const auto& worker) { return worker->HasHugePages(); });
}

// ---- Running ----------------------------------------------------------------

RunStats Engine::Run(Source& source,
                     const std::optional<TransferTotals>& totals) {
  return Execute(source, totals, {&interrupted, kNoDeadline});
}

void Engine::CleanUp(Source& source, double seconds) {
  Execute(source, std::nullopt, {nullptr, Now() + seconds});
}

RunStats Engine::Execute(Source& source,
                         const std::optional<TransferTotals>& totals,
                         const Limits& limits) {
  if (limits.interrupt != nullptr && *limits.interrupt) {
    throw Interrupted();
  }
  run_.Reset();
  for (const auto& worker : workers_) {
    worker->ResetStats();
  }

  const double start = Now();
  double seconds = 0;
  std::atomic<size_t> finished = 0;
  std::vector<std::jthread> threads =
      StartThreads([this, &source, &finished](Worker& worker) {
        worker.Work(source, transport_, *io_pool_);
        ++finished;
      });
  run_.Contain([&] {
    ProgressLine line(totals, start);
    while (finished < threads.size()) {
      CheckLimits(limits);
      line.Update(BytesDone(), source.files_done());
      std::this_thread::sleep_for(kPollInterval);
    }
    seconds = Now() - start;
    line.Finish(BytesDone(), source.files_done(), seconds);
  });
  JoinAll(threads);  // From here on, no thread uses the source any more.
  try {
    run_.ThrowFailure();
  } catch (const Interrupted&) {
    if (!source.IsComplete()) {  // Otherwise it came too late to stop anything.
      throw;
    }
  }
  return CollectStats(seconds);
}

RunStats Engine::CollectStats(double seconds) const {
  RunStats stats;
  stats.bytes = BytesDone();
  stats.seconds = seconds;
  stats.slots = slots();
  for (const auto& worker : workers_) {
    stats.slot_seconds += worker->slot_seconds();
  }
  stats.retries = run_.retries();
  return stats;
}

void Engine::CheckLimits(const Limits& limits) {
  if (run_.stopped()) {
    return;
  }
  if (limits.interrupt != nullptr && *limits.interrupt) {
    run_.Fail(std::make_exception_ptr(Interrupted()));
  } else if (Now() > limits.deadline) {
    run_.Fail(std::make_exception_ptr(Error("there was not enough time")));
  }
}

uint64_t Engine::BytesDone() const {
  uint64_t sum = 0;
  for (const auto& worker : workers_) {
    sum += worker->bytes_done();
  }
  return sum;
}

}  // namespace verbs3
