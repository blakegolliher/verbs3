// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "worker.h"

#include <curl/curl.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "answer.h"
#include "cancel.h"
#include "io_pool.h"
#include "protocol.h"
#include "request_log.h"
#include "run_stats.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "slot_buffer.h"
#include "source.h"
#include "util.h"

namespace verbs3 {
namespace {

// A worker looks around at least this often: to see that the run is stopped,
// and in case that a wakeup got lost.
constexpr double kMaxWaitSeconds = 0.05;

// Throws Error if libcurl reports a failure. `action` is what it had to do.
void CheckMulti(CURLMcode code, const std::string& action) {
  if (code != CURLM_OK) {
    throw Error("libcurl can't " + action + ": " + curl_multi_strerror(code));
  }
}

// Throws Error if the payload doesn't fit. A source that asks for the
// impossible would overwrite other memory.
void CheckSize(const Task& task, const SlotBuffer& buffer) {
  const size_t space =
      task.direction == Direction::kNone ? 0 : buffer.capacity();
  if (task.size > space) {
    throw Error(
        StrFormat("%s of %zu bytes doesn't fit into the buffer of %zu bytes",
                  task.request.method.c_str(), task.size, space));
  }
}

}  // namespace

// ---- Setting up -------------------------------------------------------------

Worker::Worker(const WorkerConfig& config, size_t first_slot, size_t slot_count)
    : config_(config), multi_(curl_multi_init()) {
  if (!multi_) {
    throw Error("can't initialize libcurl");
  }
  slots_.reserve(slot_count);
  for (size_t i = 0; i < slot_count; ++i) {
    slots_.push_back(std::make_unique<Slot>(config_, first_slot + i));
  }
  slots_in_[static_cast<size_t>(SlotState::kIdle)] = slot_count;
  returned_.reserve(slot_count);
}

void Worker::PrepareSlots() {
  for (const auto& slot : slots_) {
    if (config_.run->stopped()) {
      return;
    }
    ThrowIfInterrupted();
    PrepareSlot(*slot, /*needs_buffer=*/true);
  }
}

void Worker::PrepareSlot(Slot& slot, bool needs_buffer) {
  if (!slot.connection) {
    auto connection = std::make_unique<S3Connection>(config_.s3, slot.index);
    // This comes first, because it can fail.
    slot_of_[connection->handle()] = &slot;
    slot.connection = std::move(connection);
  }
  if (needs_buffer) {
    slot.buffer.Allocate();
  }
}

void Worker::FillBuffersWithRandomData() {
  for (const auto& slot : slots_) {
    FillRandom(slot->buffer.data(), slot->buffer.capacity());
  }
}

bool Worker::HasHugePages() const {
  return std::all_of(slots_.begin(), slots_.end(), [](const auto& slot) {
    return slot->buffer.HasHugePages();
  });
}

void Worker::ResetStats() {
  bytes_done_ = 0;
  worker_seconds_ = {};
  const std::lock_guard lock(mutex_);
  io_seconds_ = {};
}

SlotSeconds Worker::slot_seconds() const {
  SlotSeconds sum = worker_seconds_;
  const std::lock_guard lock(mutex_);
  sum += io_seconds_;
  return sum;
}

// ---- The loop ---------------------------------------------------------------

void Worker::Work(Source& source, Transport transport, IoPool& pool) noexcept {
  source_ = &source;
  transport_ = transport;
  pool_ = &pool;
  config_.run->Contain([this] { Loop(); });
  CollectAnswers();
  DetachRunningRequests();
  WaitForIoThreads();
  GiveUpTasks();
  source_ = nullptr;
  pool_ = nullptr;
}

void Worker::Loop() {
  for (const auto& slot : slots_) {
    Begin(*slot);
  }
  while (HasTasks() && !config_.run->stopped()) {
    HandleReturnedSlots();
    StartDueRetries();
    // After the last task there is nothing to wait for.
    if (!HandleFinishedRequests() && HasTasks()) {
      WaitForEvents();
    }
  }
}

void Worker::HandleReturnedSlots() {
  // At most one per slot, because the network has to go on, too.
  for (size_t i = 0; i < slots_.size(); ++i) {
    Slot* slot = nullptr;
    {
      const std::lock_guard lock(mutex_);
      if (returned_.empty()) {
        return;
      }
      slot = returned_.front();
      // This moves the pointers of the other slots, which are few.
      returned_.erase(returned_.begin());
    }
    const bool was_filling = slot->state == SlotState::kFilling;
    Enter(*slot, SlotState::kIdle);
    if (config_.run->stopped()) {  // Then the buffer may be only half full.
      return;
    }
    if (was_filling) {
      StartRequest(*slot);
    } else {
      Begin(*slot);
    }
  }
}

void Worker::StartDueRetries() {
  if (CountIn(SlotState::kBackoff) == 0) {
    return;
  }
  for (const auto& slot : slots_) {
    const double now = Now();
    if (slot->state == SlotState::kBackoff && now >= slot->retry_at) {
      worker_seconds_.backoff += now - slot->backoff_since;
      StartRequest(*slot);
    }
  }
}

bool Worker::HandleFinishedRequests() {
  int running = 0;
  CheckMulti(curl_multi_perform(multi_.get(), &running), "transfer data");
  bool found_any = false;
  while (const std::optional<FinishedRequest> finished = NextFinished()) {
    HandleOutcome(*finished->slot, TakeAnswer(*finished));
    found_any = true;
  }
  return found_any;
}

void Worker::WaitForEvents() {
  double seconds = kMaxWaitSeconds;
  if (CountIn(SlotState::kBackoff) > 0) {
    for (const auto& slot : slots_) {
      if (slot->state == SlotState::kBackoff) {
        seconds = std::clamp(slot->retry_at - Now(), 0.0, seconds);
      }
    }
  }
  const int milliseconds = static_cast<int>(seconds * 1000);
  CheckMulti(curl_multi_poll(multi_.get(), nullptr, 0, milliseconds, nullptr),
             "wait for data");
}

// ---- After the loop ---------------------------------------------------------

void Worker::CollectAnswers() noexcept {
  while (const std::optional<FinishedRequest> finished = NextFinished()) {
    config_.run->Contain([&] { TakeAnswer(*finished); });
  }
}

void Worker::DetachRunningRequests() noexcept {
  for (const auto& slot : slots_) {
    if (slot->state != SlotState::kSending) {
      continue;
    }
    if (slot->connection->sent()) {
      slot->is_unclear = true;
      config_.run->Contain(
          [&] { source_->AttemptEnded(slot->task, S3Response()); });
    }
    CURL* const easy = slot->connection->handle();
    if (curl_multi_remove_handle(multi_.get(), easy) != CURLM_OK) {
      // Then the destructor of the connection removes its handle from libcurl,
      // whatever state the handle is in.
      slot_of_.erase(easy);
      slot->connection.reset();
    }
  }
}

void Worker::WaitForIoThreads() noexcept {
  std::unique_lock lock(mutex_);
  slot_returned_.wait(lock, [this] { return returned_.size() == SlotsInIo(); });
  returned_.clear();
}

void Worker::GiveUpTasks() noexcept {
  for (const auto& slot : slots_) {
    Enter(*slot, SlotState::kIdle);
    config_.run->Contain([&] { slot->buffer.RetireIfExposed(); });
    if (slot->is_unclear) {
      config_.run->Contain([&] { source_->Abandoned(slot->task); });
    }
    slot->task = {};  // The next run has nothing to do with it.
    slot->is_unclear = false;
  }
}

// ---- The way of a task ------------------------------------------------------

void Worker::Enter(Slot& slot, SlotState state) {
  --slots_in_[static_cast<size_t>(slot.state)];
  ++slots_in_[static_cast<size_t>(state)];
  slot.state = state;
}

void Worker::Begin(Slot& slot) {
  slot.task = {};
  slot.failures = 0;
  slot.is_unclear = false;
  if (config_.run->stopped()) {
    return;
  }
  PrepareSlot(slot, source_->UsesBuffers());
  slot.task.slot = slot.index;
  if (!source_->Next(slot.task, slot.buffer.data())) {
    return;
  }
  CheckSize(slot.task, slot.buffer);
  if (source_->NeedsFill(slot.task)) {
    Submit(slot, IoOperation::kFill);
  } else {
    StartRequest(slot);
  }
}

void Worker::Submit(Slot& slot, IoOperation operation) {
  const double queued_at = Now();
  pool_->Submit([this, &slot, operation, queued_at](S3Connection& control) {
    const double started_at = Now();
    const double control_before = control.busy_seconds();
    RunIo(slot, operation, control);
    SlotSeconds spent;
    spent.queue = started_at - queued_at;
    spent.control = control.busy_seconds() - control_before;
    spent.files = Now() - started_at - spent.control;
    ReturnSlot(slot, spent);
  });
  Enter(slot, operation == IoOperation::kFill ? SlotState::kFilling
                                              : SlotState::kDraining);
}

void Worker::RunIo(Slot& slot, IoOperation operation,
                   S3Connection& control) noexcept {
  if (config_.run->stopped()) {
    return;
  }
  config_.run->Contain([&] {
    switch (operation) {
      case IoOperation::kFill:
        source_->Fill(slot.task, slot.buffer.data(), control);
        break;
      case IoOperation::kDrain:
        source_->Drain(slot.task, slot.buffer.data(), control);
        bytes_done_ += slot.task.size;
        break;
    }
  });
}

void Worker::ReturnSlot(Slot& slot, const SlotSeconds& spent) noexcept {
  {
    const std::lock_guard lock(mutex_);
    io_seconds_ += spent;
    returned_.push_back(&slot);
    slot_returned_.notify_one();
  }
  // If this fails, the worker notices the slot a little later. The handle still
  // exists, even if the run is over by now, because the threads of the pool end
  // before the workers do.
  static_cast<void>(curl_multi_wakeup(multi_.get()));
}

void Worker::StartRequest(Slot& slot) {
  S3Request& request = slot.task.request;
  request.payload = slot.buffer.PayloadFor(slot.task, transport_,
                                           slot.connection->path().nic);
  if (UsesRdma(request)) {
    request.patience_seconds = config_.rdma_patience_seconds;
  }
  CURL* const easy = slot.connection->Start(request);
  CheckMulti(curl_multi_add_handle(multi_.get(), easy), "start a request");
  if (UsesRdma(request)) {
    slot.buffer.Expose();
  }
  Enter(slot, SlotState::kSending);
}

std::optional<Worker::FinishedRequest> Worker::NextFinished() {
  int left = 0;
  while (const CURLMsg* message = curl_multi_info_read(multi_.get(), &left)) {
    if (message->msg == CURLMSG_DONE) {
      return FinishedRequest{slot_of_.at(message->easy_handle),
                             message->data.result};
    }
  }
  return std::nullopt;
}

Worker::Outcome Worker::TakeAnswer(const FinishedRequest& finished) {
  Slot& slot = *finished.slot;
  const Task& task = slot.task;
  const bool was_unclear = std::exchange(slot.is_unclear, true);
  CheckMulti(curl_multi_remove_handle(multi_.get(), slot.connection->handle()),
             "end a request");
  Enter(slot, SlotState::kIdle);
  Outcome outcome;
  outcome.response = slot.connection->Finish(finished.result);
  const S3Response& response = outcome.response;
  worker_seconds_.data += response.seconds;
  source_->AttemptEnded(task, response);

  outcome.problem = PayloadProblem(task.request, response);
  if (outcome.problem.empty() && UsesRdma(task.request) &&
      task.direction == Direction::kDownload) {
    outcome.problem = slot.buffer.MissingDataProblem(task.size);
  }
  if (config_.s3->verbosity > 0 && task.direction != Direction::kNone) {
    LogRequest(task, response, /*with_headers=*/config_.s3->verbosity > 1);
  }
  if (outcome.problem.empty()) {
    // The server says that it is done, and all of the data is there.
    slot.buffer.EndExposure();
    slot.is_unclear = false;
  } else {
    // After a 2xx, the server did act, but the data or the proof is incomplete.
    slot.is_unclear = was_unclear || response.HasSuccessStatus() ||
                      Classify(response) == Answer::kUnclear;
    outcome.problem = Describe(task) + ": " + outcome.problem;
  }
  return outcome;
}

void Worker::HandleOutcome(Slot& slot, const Outcome& outcome) {
  if (!outcome.problem.empty()) {
    HandleFailure(slot, outcome);
    return;
  }
  switch (source_->Finish(slot.task, outcome.response, slot.buffer.data())) {
    case FinishAction::kDrain:
      Submit(slot, IoOperation::kDrain);
      break;
    case FinishAction::kComplete:
      bytes_done_ += slot.task.size;
      Begin(slot);
      break;
  }
}

void Worker::HandleFailure(Slot& slot, const Outcome& outcome) {
  ++slot.failures;
  if (slot.failures < slot.task.max_attempts &&
      IsRetryable(slot.task.request, outcome.response)) {
    Retry(slot, outcome.problem);
    return;
  }
  if (!source_->Tolerate(slot.task, outcome.response, outcome.problem)) {
    throw Error(outcome.problem);
  }
  slot.buffer.RetireIfExposed();
  Begin(slot);
}

void Worker::Retry(Slot& slot, const std::string& problem) {
  const Task& task = slot.task;
  try {
    slot.buffer.ReplaceIfExposed(
        task.direction == Direction::kUpload ? task.size : 0);
  } catch (const Error& e) {
    throw Error(problem + ". It can't be repeated: " + e.what());
  }
  config_.run->AddRetry(slot.failures, problem);
  if (config_.s3->verbosity > 0) {
    std::fprintf(stderr, "retrying %s\n", problem.c_str());
  }
  slot.backoff_since = Now();
  slot.retry_at = slot.backoff_since + config_.retry_delay(slot.failures);
  Enter(slot, SlotState::kBackoff);
}

}  // namespace verbs3
