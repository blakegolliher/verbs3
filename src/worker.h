// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// One thread of an engine, and the request slots that it drives.
#ifndef VERBS3_WORKER_H_
#define VERBS3_WORKER_H_

#include <curl/curl.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "cancel.h"
#include "io_pool.h"
#include "protocol.h"
#include "rdma.h"
#include "run_state.h"
#include "run_stats.h"
#include "s3_config.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "slot_buffer.h"
#include "source.h"

namespace verbs3 {

// What all workers of an engine have in common. What the pointers point to must
// outlive the workers.
struct WorkerConfig {
  const S3Config* s3 = nullptr;  // Needed.
  // Null for buffers that are only for HTTP.
  Rdma* rdma = nullptr;
  RunState* run = nullptr;  // Needed.
  size_t buffer_size = 0;
  // The S3Request::patience_seconds of a request that moves data by RDMA.
  int rdma_patience_seconds = 0;
  // Returns how many seconds to wait after so many failed attempts.
  double (*retry_delay)(int failures) = RetryDelay;
};

// Drives a number of request slots with one curl_multi loop. A slot has a
// registered buffer and one request at a time. The slots share the open
// connections of the worker: a request takes one that fits its path.
//
// Disk I/O runs on the threads of an IoPool, so that the disk and the network
// never wait for each other. Meanwhile, the slot belongs to such a thread.
//
// Except for bytes_done(), only one thread at a time may call the functions.
class Worker {
 public:
  // Numbers its slots from `first_slot` on. Throws Error.
  Worker(const WorkerConfig& config, size_t first_slot, size_t slot_count);
  Worker(const Worker&) = delete;
  Worker& operator=(const Worker&) = delete;
  // No thread of an IoPool may still use the worker.
  ~Worker() = default;

  // Opens what every slot needs. Returns early if the run is stopped. Throws
  // Error, or Interrupted after Ctrl-C.
  void PrepareSlots();
  // Fills all of the buffers.
  void FillBuffersWithRandomData();
  // Returns true if all buffers consist of huge pages.
  bool HasHugePages() const;

  // Forgets what the last run did.
  void ResetStats();
  // Works until the source has nothing left to do or the run is stopped. A
  // failure stops the run. Afterwards nothing uses the source any more, and no
  // server can reach a buffer that will be used again.
  void Work(Source& source, Transport transport, IoPool& pool) noexcept;

  // Returns the size of all tasks that are complete by now.
  uint64_t bytes_done() const { return bytes_done_; }
  // Returns what the slots did since ResetStats().
  SlotSeconds slot_seconds() const;

 private:
  // Where a slot is, and so who may touch it: the I/O thread while it fills or
  // drains, otherwise only the worker.
  //
  //   kIdle -> kFilling -> kSending -> kDraining -> kIdle
  //                          |   ^
  //                          v   |
  //                        kBackoff
  //
  // Without a need to fill or drain, those are left out. Between two of these
  // states a slot is kIdle for a moment, except after kBackoff. Enter() is the
  // only place that changes the state, and only these call it:
  //
  //   Submit()               to kFilling or kDraining. An I/O thread gets the
  //                          slot.
  //   HandleReturnedSlots()  back to kIdle, once that thread has put the slot
  //                          into returned_
  //   StartRequest()         to kSending, from kIdle or kBackoff
  //   TakeAnswer()           to kIdle. Then HandleOutcome() decides what comes
  //                          next.
  //   Retry()                to kBackoff, until StartDueRetries() ends it
  //   GiveUpTasks()          to kIdle, whatever the state was, after the loop
  enum class SlotState {
    // Has no task, or the worker is just deciding what comes next.
    kIdle,
    kFilling,
    // libcurl has the request.
    kSending,
    kDraining,
    // Waits until `retry_at`.
    kBackoff,
  };

  // What an I/O thread does for a slot: Source::Fill() or Source::Drain().
  enum class IoOperation { kFill, kDrain };

  struct Slot {
    Slot(const WorkerConfig& config, size_t slot_index)
        : index(slot_index), buffer(config.buffer_size, config.rdma) {}

    const size_t index;
    // Null before the first use, and after libcurl failed.
    std::unique_ptr<S3Connection> connection;
    SlotBuffer buffer;
    Task task;
    SlotState state = SlotState::kIdle;
    // How many attempts of the request have failed.
    int failures = 0;
    // True if no attempt succeeded, but after one of them the server may have
    // done what the task asks for, completely or not.
    bool is_unclear = false;
    // When the last kBackoff began, and when it ends: times of Now().
    double backoff_since = 0;
    double retry_at = 0;
  };

  struct MultiDeleter {
    void operator()(CURLM* multi) const { curl_multi_cleanup(multi); }
  };

  // A request that libcurl is done with.
  struct FinishedRequest {
    Slot* slot;
    CURLcode result;
  };

  // What came of one attempt of a request.
  struct Outcome {
    S3Response response;
    // Empty if the request succeeded and all of its payload moved.
    std::string problem;
  };

  static constexpr size_t kSlotStateCount =
      static_cast<size_t>(SlotState::kBackoff) + 1;

  // ---- The first half of Work() ----

  // Runs tasks until there are no more or the run is stopped. The functions
  // below are its steps. An exception from any of them ends the run.
  void Loop();
  // Goes on with the slots that the I/O threads are done with.
  void HandleReturnedSlots();
  // Repeats the requests whose pause is over.
  void StartDueRetries();
  // Goes on with the slots whose request has ended. Returns false if there were
  // none.
  bool HandleFinishedRequests();
  // Waits until there is something to do for one of these steps.
  void WaitForEvents();

  // ---- The second half of Work() ----
  //
  // Normally all slots are idle by then. After a failure or Ctrl-C, these take
  // them all back, in this order.

  // Looks at the answers that came, but that the loop didn't get to.
  void CollectAnswers() noexcept;
  // Takes the requests away from libcurl that have no answer yet.
  void DetachRunningRequests() noexcept;
  // Waits until no I/O thread has a slot any more.
  void WaitForIoThreads() noexcept;
  // Makes sure that no server can reach a buffer that will be used again, and
  // names the tasks with an unknown end. By then, all slots are the worker's.
  void GiveUpTasks() noexcept;

  // ---- The way of a task through its slot ----

  // Changes the state of the slot.
  void Enter(Slot& slot, SlotState state);
  // Makes what the slot is missing: everything at first, and later what was
  // given up after a failure. Throws Error.
  void PrepareSlot(Slot& slot, bool needs_buffer);
  // Gives an idle slot its next task. Without one, it stays idle. Throws Error.
  void Begin(Slot& slot);
  // Hands the slot to an I/O thread, until HandleReturnedSlots() or
  // WaitForIoThreads() takes it back. If this throws, the slot stays the
  // worker's.
  void Submit(Slot& slot, IoOperation operation);
  // Runs on an I/O thread.
  void RunIo(Slot& slot, IoOperation operation, S3Connection& control) noexcept;
  // The last thing that an I/O thread does with a slot. `spent` is what the
  // slot did meanwhile.
  void ReturnSlot(Slot& slot, const SlotSeconds& spent) noexcept;
  // Gives the request to libcurl, which sends it with the next step. Throws
  // Error.
  void StartRequest(Slot& slot);
  // Returns a request that has ended, or nothing.
  std::optional<FinishedRequest> NextFinished();
  // Notes what the answer says about the task and its buffer. Throws Error, and
  // then the task stays unclear.
  Outcome TakeAnswer(const FinishedRequest& finished);
  // Goes on with a task after its request: with the drain, another attempt or
  // the next task. Throws Error.
  void HandleOutcome(Slot& slot, const Outcome& outcome);
  // Decides whether a failed request is repeated or tolerated. Otherwise throws
  // Error, which ends the run.
  void HandleFailure(Slot& slot, const Outcome& outcome);
  // Lets the request wait for another attempt, with a buffer that no server
  // knows. Throws Error if there is none.
  void Retry(Slot& slot, const std::string& problem);

  size_t CountIn(SlotState state) const {
    return slots_in_[static_cast<size_t>(state)];
  }
  size_t SlotsInIo() const {
    return CountIn(SlotState::kFilling) + CountIn(SlotState::kDraining);
  }
  bool HasTasks() const { return CountIn(SlotState::kIdle) < slots_.size(); }

  const WorkerConfig config_;
  // Above the slots, so that their connections end first.
  std::unique_ptr<CURLM, MultiDeleter> multi_;
  std::vector<std::unique_ptr<Slot>> slots_;
  // By the handle of its connection.
  std::unordered_map<CURL*, Slot*> slot_of_;
  // How many slots are in each state.
  std::array<size_t, kSlotStateCount> slots_in_{};

  // Only during Work().
  Source* source_ = nullptr;
  IoPool* pool_ = nullptr;
  Transport transport_ = Transport::kTcp;

  // I/O threads add to it, too.
  std::atomic<uint64_t> bytes_done_{0};
  // The part that the worker measures: `data` and `backoff`.
  SlotSeconds worker_seconds_;

  mutable std::mutex mutex_;
  std::condition_variable slot_returned_;
  // The slots whose fill or drain ended, in this order. An I/O thread that puts
  // one here is done with it. Has room for all slots, so adding one can't fail.
  std::vector<Slot*> returned_;  // Guarded by mutex_.
  // The part that the I/O threads measure.
  SlotSeconds io_seconds_;  // Guarded by mutex_.
};

}  // namespace verbs3

#endif  // VERBS3_WORKER_H_
