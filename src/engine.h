// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The transfer engine: threads x concurrency slots, each with a registered
// buffer and one request at a time. Every worker thread drives its slots with
// one curl_multi loop, and they share its open connections: a request takes one
// that fits its path. Disk I/O runs on separate threads, so that the disk and
// the network never wait for each other.
#ifndef VERBS3_ENGINE_H_
#define VERBS3_ENGINE_H_

#include <array>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "buffer.h"
#include "cancel.h"
#include "io_pool.h"
#include "plan.h"
#include "protocol.h"
#include "rdma.h"
#include "s3.h"

namespace verbs3 {

enum class Transfer { kNone, kUpload, kDownload };

// One S3 request and, for data requests, the object range that moves with it.
// The engine sets req.payload.
struct Task {
  S3Request req;
  Transfer transfer = Transfer::kNone;
  size_t len = 0;       // payload bytes, 0 also for an empty object
  uint64_t offset = 0;  // in the object
  // which file or object this is a part of. Only the source knows what the
  // number means.
  size_t item = 0;
  uint32_t part = 0;  // from 0
  // where the engine runs it, and only it. Known in Next() already.
  size_t slot = 0;
  int attempts = 4;
  // Set by the engine: no attempt succeeded, but after one of them the server
  // may have done what the task asks for, completely or not.
  bool unclear = false;
};

// What has to happen after a request that succeeded
enum class FinishAction {
  kComplete,  // nothing, the task is done
  kDrain,     // Drain(), and then the task is done
};

// Where the engine gets its work from. Next() and Finish() run on worker
// threads and must not block. Fill() and Drain() run on I/O threads and may,
// but return soon after control.Cancelled(). All can be called from several
// threads at once, but only by one for the same task. None is called after
// Run().
class Source {
 public:
  virtual ~Source() = default;
  // False: no task has a payload, and `buf` may be null. Such work can be done
  // even if memory is short.
  virtual bool UsesBuffers() const { return true; }
  virtual bool Next(Task& t, char* buf) = 0;  // false: nothing left to do
  virtual bool NeedsFill(const Task&) { return false; }
  // before the request
  virtual void Fill(Task&, char* /*buf*/, S3Conn& /*control*/) {}
  // An attempt of the request ended, whatever came of it: also if another one
  // follows, or if the run ends in the meantime. So this sees every answer of
  // the server. A request that was still running when the run ended has an
  // empty response, which Classify() calls unclear. Called on a worker thread,
  // before Finish(), Tolerate() or Abandoned().
  virtual void AttemptEnded(const Task&, const S3Response&) {}
  virtual FinishAction Finish(Task&, const S3Response&, char* /*buf*/) {
    return FinishAction::kComplete;
  }
  // after the request
  virtual void Drain(Task&, char* /*buf*/, S3Conn& /*control*/) {}
  // The request of this task failed for good. False: that ends the run.
  virtual bool Tolerate(const Task&, const S3Response&,
                        const std::string& /*problem*/) {
    return false;
  }
  // The run ends without knowing what became of this task: the server may have
  // done what it asks for, completely or not. Called before Run() returns, from
  // a worker thread, and no other call for this task follows.
  virtual void Abandoned(const Task&) {}
  // For the progress, while the run goes on
  virtual size_t files_done() const { return 0; }
  // everything was transferred and finished
  virtual bool IsComplete() const { return false; }
};

struct EngineConfig {
  BufferPlan buffers;
  int verbose = 0;
  double (*retry_delay)(int failures) = RetryDelay;  // seconds
};

// What a run shows of its progress. The source counts the files.
struct Progress {
  std::string verb;  // "Uploading"
  uint64_t total_bytes = 0;
  size_t total_files = 0;
};

struct RetryStats {
  uint64_t requests = 0;             // that had to be sent more than once
  uint64_t retries = 0;              // how often in all
  std::vector<std::string> reasons;  // of the first few
};
void PrintRetries(const RetryStats& stats);  // nothing if there were none

// What the slots did, in seconds, added up over all of them. What is missing to
// slots x time had nothing to do.
struct SlotSeconds {
  double queue = 0;  // waited for an I/O thread
  // was in Fill() or Drain(), but not in a control request there
  double files = 0;
  // control requests of Fill() and Drain(), with the pauses between their
  // attempts
  double control = 0;
  // requests of the engine, every attempt from its start to its complete reply
  double data = 0;
  double backoff = 0;  // waited before another attempt
};

struct RunStats {
  uint64_t bytes = 0;
  double seconds = 0;
  size_t slots = 0;
  SlotSeconds slot_seconds;  // incomplete if the run failed
  RetryStats retries;
};
// Several lines for the user, or nothing if nothing was measured
std::string SlotTimeText(const RunStats& stats);

class Engine {
 public:
  // `rdma` is null for TCP. Allocates and registers all buffers of the plan.
  Engine(const S3Config& s3, const EngineConfig& cfg, Rdma* rdma);
  // A run leaves nothing behind that could still use a member, so the order of
  // the members is all that matters here.
  ~Engine() = default;
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;

  // Opens the connections before the first run, so that a measurement doesn't
  // include it. It takes a request for the bucket on each of them. Not being
  // allowed to make it is no error, because runs need permissions only for
  // objects.
  void OpenConnections(const std::string& bucket);
  // Runs until the source has no more work. Throws the first error, or
  // Interrupted after Ctrl-C. The engine can be used again in every case.
  RunStats Run(Source& source, const Progress* progress = nullptr);
  // The same for work that has to be done even after Ctrl-C, but with an end:
  // gives up after `seconds`.
  void CleanUp(Source& source, double seconds);

  void FillBuffers();  // with random data
  // For the next runs. At first it is RDMA if the buffers are registered, and
  // they stay so in any case. Throws Error if RDMA is asked for without them.
  void SetTransport(Transport transport);
  const BufferPlan& buffers() const { return cfg_.buffers; }
  size_t slots() const { return cfg_.buffers.slots(); }
  bool HasHugePages() const;  // for all buffers

 private:
  // Where a slot is, and so who may touch it: the I/O thread while it fills or
  // drains, otherwise only the worker.
  //
  //   kIdle -> kFilling -> kSending -> kDraining -> kIdle
  //                          |   ^
  //                          v   |
  //                        kBackoff
  //
  // Without a need to fill or drain, those are left out. Enter() is the only
  // place that changes the state.
  enum class SlotState {
    kIdle,  // no task, or the worker is just deciding what comes next
    kFilling,
    kSending,  // libcurl has the request
    kDraining,
    kBackoff,  // waits until retry_at
  };
  static constexpr size_t kSlotStates = 5;
  enum class IoOperation { kFill, kDrain };

  struct Slot {
    size_t index = 0;
    // null: Prepare() makes one, like for the buffer
    std::unique_ptr<S3Conn> conn;
    std::unique_ptr<TransferBuffer> buffer;
    // A server got a token for the buffer, and there is no sign that it is done
    // with it.
    bool exposed = false;
    uint64_t stamp = 0;  // see arrival.h
    Task task;
    SlotState state = SlotState::kIdle;
    int failures = 0;  // of the task's request
    double backoff_since = 0, retry_at = 0;

    char* data() const { return buffer ? buffer->data() : nullptr; }
  };

  struct MultiCleanup {
    void operator()(CURLM* multi) const { curl_multi_cleanup(multi); }
  };
  struct Worker {
    // above the slots, so that their connections end first
    std::unique_ptr<CURLM, MultiCleanup> multi;
    std::vector<std::unique_ptr<Slot>> slots;
    std::unordered_map<CURL*, Slot*> slot_of;
    std::array<size_t, kSlotStates> slots_in{};
    double data_seconds = 0, backoff_seconds = 0;  // see SlotSeconds
    // of the tasks that are complete, even if a stop came before the next step
    std::atomic<uint64_t> bytes{0};

    // The slots whose fill or drain ended. An I/O thread that puts one here is
    // done with it.
    std::mutex mutex;
    std::condition_variable slot_returned;
    // guarded by mutex; has room for all slots, so adding one can't fail
    std::vector<Slot*> returned;
    SlotSeconds io_seconds;  // guarded by mutex

    size_t count(SlotState state) const {
      return slots_in[static_cast<size_t>(state)];
    }
    size_t SlotsInIo() const {
      return count(SlotState::kFilling) + count(SlotState::kDraining);
    }
    size_t SlotsWithTask() const {
      return slots.size() - count(SlotState::kIdle);
    }
  };

  // Calls the function for each worker, on a thread of its own. If a thread
  // can't start, that counts as a failure of the run, so the others end soon.
  // Destroying the result waits for them.
  std::vector<std::jthread> StartThreads(
      const std::function<void(Worker&)>& function);
  void Prepare(Worker& w, Slot& s, bool buffer);
  void ResetRun();
  RunStats Execute(Source& source, const Progress* progress,
                   const CancelFlag* interrupt, double deadline);

  uint64_t BytesDone() const;
  SlotSeconds SumSlotSeconds();

  void Work(Worker& w) noexcept;
  void HandleReturnedSlots(Worker& w);
  void StartDueRetries(Worker& w);
  bool HandleFinishedRequests(Worker& w);  // false: there were none
  // Of a request that has ended, or null. Sets how it ended.
  static Slot* NextFinished(Worker& w, CURLcode& result);
  void Wait(Worker& w);
  void ShutDown(Worker& w) noexcept;

  static void Enter(Worker& w, Slot& s, SlotState state);
  void Begin(Worker& w, Slot& s);
  void CheckTask(const Slot& s) const;
  void Submit(Worker& w, Slot& s, IoOperation operation);
  void RunIo(Worker& w, Slot& s, IoOperation operation,
             S3Conn& control) noexcept;
  Payload PayloadFor(const Slot& s) const;
  void StartRequest(Worker& w, Slot& s);
  // Notes what the answer says about the task and its buffer, sets `r`, and
  // returns what went wrong, or nothing. The task stays unclear if this throws.
  std::string TakeAnswer(Worker& w, Slot& s, CURLcode result, S3Response& r);
  void RequestDone(Worker& w, Slot& s, CURLcode result);
  void RequestFailed(Worker& w, Slot& s, const S3Response& r,
                     const std::string& problem);
  void Retry(Worker& w, Slot& s, const std::string& problem);
  void RetireBuffer(Slot& s);
  void ReplaceBuffer(Slot& s);
  void LogRequest(const Slot& s, const S3Response& r);

  // Ends the run. Only the first failure is kept.
  void Fail(std::exception_ptr reason) noexcept;
  void ThrowFailure();  // if there is one, and forgets it

  const S3Config& s3_;
  const EngineConfig cfg_;
  Rdma* const rdma_;  // buffers are registered with this one
  Transport transport_;
  const size_t buf_size_;
  std::vector<std::unique_ptr<Worker>> workers_;

  Source* source_ = nullptr;  // only during a run
  CancelFlag stop_{false};
  std::mutex mutex_;
  std::exception_ptr failure_;  // guarded by mutex_
  RetryStats retries_;          // guarded by mutex_

  // last, so that its threads end before anything they use
  std::unique_ptr<IoPool> pool_;
};

}  // namespace verbs3

#endif  // VERBS3_ENGINE_H_
