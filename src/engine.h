// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The transfer engine: takes tasks from a Source and runs many of them at a
// time, on the threads of its workers.
#ifndef VERBS3_ENGINE_H_
#define VERBS3_ENGINE_H_

#include <cstddef>
#include <cstdint>
#include <functional>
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
#include "run_state.h"
#include "run_stats.h"
#include "s3_config.h"
#include "source.h"
#include "worker.h"

namespace verbs3 {

// How an engine works, whatever the work is.
struct EngineConfig {
  BufferPlan buffers;
  // See Options::verbose.
  int verbose = 0;
  // Returns how many seconds to wait after so many failed attempts.
  double (*retry_delay)(int failures) = RetryDelay;
};

// Example:
//   Engine engine(&s3_config, engine_config, rdma.get());
//   MySource source;
//   const RunStats stats = engine.Run(source);
//
// Only one thread at a time may call the functions.
class Engine {
 public:
  // Allocates all buffers of the plan. If there is an `rdma`, also registers
  // them. Without one, the engine can only use TCP. `*s3` and `*rdma` must
  // outlive the engine. Throws Error.
  Engine(const S3Config* s3, const EngineConfig& config, Rdma* rdma);
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;
  // A run leaves nothing behind that could still use a member, so the order of
  // the members is all that matters here.
  ~Engine() = default;

  // Opens the connections before the first run, so that a measurement doesn't
  // include that. It takes a request for the bucket on each of them. Not being
  // allowed to make it is no error, because runs need permissions only for
  // objects. Throws Error, or Interrupted after Ctrl-C.
  void OpenConnections(const std::string& bucket);

  // Runs until the source has no more work. With a `progress`, shows it
  // meanwhile. Throws the first error, or Interrupted after Ctrl-C. The engine
  // can be used again in every case.
  RunStats Run(Source& source,
               const std::optional<Progress>& progress = std::nullopt);
  // Does the same for work that has to be done even after Ctrl-C, but with an
  // end: throws Error if it takes more than so many seconds.
  void CleanUp(Source& source, double seconds);

  // Fills all of the buffers, for uploads that take their data from there.
  // Throws Error.
  void FillBuffersWithRandomData();
  // Chooses the transport of the next runs. At first it is RDMA if the buffers
  // are registered. They stay registered in any case. Throws Error if RDMA is
  // asked for without that.
  void SetTransport(Transport transport);

  const BufferPlan& buffers() const { return config_.buffers; }
  size_t slots() const { return config_.buffers.slots(); }
  // Returns true if all buffers consist of huge pages.
  bool HasHugePages() const;

 private:
  // What ends a run before its source has no more work.
  struct Limits {
    // Null: nothing interrupts it.
    const CancelFlag* interrupt;
    // A time of Now().
    double deadline;
  };

  // Calls the function for each worker, on a thread of its own. An exception
  // stops the run. If a thread can't start, that does so, too, and the result
  // has fewer threads. Destroying the result waits for the threads.
  std::vector<std::jthread> StartThreads(
      const std::function<void(Worker&)>& function);
  // Does the same, but waits for all of them. Throws the first failure.
  void ForEachWorker(const std::function<void(Worker&)>& function);

  // Runs until the source has no more work or a limit is reached. Throws the
  // first error, or Interrupted.
  RunStats Execute(Source& source, const std::optional<Progress>& progress,
                   const Limits& limits);
  // Returns what the workers and the run have counted.
  RunStats CollectStats(double seconds) const;
  // Stops the run if it reached a limit.
  void CheckLimits(const Limits& limits);
  // Returns the size of all tasks that are complete by now.
  uint64_t BytesDone() const;

  const S3Config* const s3_;
  const EngineConfig config_;
  Rdma* const rdma_;
  Transport transport_;
  RunState run_;
  std::vector<std::unique_ptr<Worker>> workers_;
  // Last, so that its threads end before anything they use.
  std::unique_ptr<IoPool> io_pool_;
};

}  // namespace verbs3

#endif  // VERBS3_ENGINE_H_
