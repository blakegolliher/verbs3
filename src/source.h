// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The work of an engine: tasks, and the source that hands them out.
#ifndef VERBS3_SOURCE_H_
#define VERBS3_SOURCE_H_

#include <cstddef>
#include <cstdint>
#include <string>

#include "cancel.h"
#include "s3_connection.h"
#include "s3_message.h"

namespace verbs3 {

// One S3 request and, for data requests, the object range that moves with it.
struct Task {
  // The engine sets its payload.
  S3Request request;
  Direction direction = Direction::kNone;
  // Bytes of the payload. Also 0 for an empty object.
  size_t size = 0;
  // Where the payload starts in the object.
  uint64_t offset = 0;
  // Which file or object this is a part of. Only the source knows what the
  // number means.
  size_t item = 0;
  // Counted from 0.
  uint32_t part = 0;
  // Where the engine runs the task. Set before Source::Next(), which must not
  // change it.
  size_t slot = 0;
  // How often the request is sent at most, if it fails for a reason that may
  // pass.
  int max_attempts = kMaxAttempts;
  // Set by the engine: no attempt succeeded, but after one of them the server
  // may have done what the task asks for, completely or not.
  bool unclear = false;
};

// What has to happen after a request that succeeded.
enum class FinishAction {
  // Nothing, the task is done.
  kComplete,
  // Source::Drain(), and then the task is done.
  kDrain,
};

// Where the engine gets its work from. For example, this is what happens to one
// part of a file that is uploaded, if the server is too busy at first:
//
//   Next()          worker  "Part 3 of this file." NeedsFill() says yes.
//   Fill()          I/O     reads the part into the buffer
//   AttemptEnded()  worker  the server answered 503, so the engine waits
//   AttemptEnded()  worker  the server answered 200
//   Finish()        worker  notes the part. If it was the last one, kDrain.
//   Drain()         I/O     completes the upload
//
// Every task ends in one of these ways:
// - Finish() returned kComplete, or Drain() returned.
// - The request failed for good, and Tolerate() returned true.
// - The run ended. If the server may have done what the task asks for, the last
//   call is Abandoned(), also after a Tolerate() that returned false.
//
// Fill() and Drain() move data between buffers and disks, and run on I/O
// threads. They may block, but have to return soon after `control.Cancelled()`.
// files_done() and IsComplete() run on the thread that called Engine::Run(),
// and all others on worker threads. These must not block. All can be called
// from several threads at once, but only by one for the same task. None is
// called after Engine::Run() has returned.
//
// All may throw Error, which ends the run, except UsesBuffers(), files_done()
// and IsComplete().
class Source {
 public:
  Source(const Source&) = delete;
  Source& operator=(const Source&) = delete;
  virtual ~Source() = default;

  // Returns false if no task has a payload. Such work can be done even if
  // In all of these, `buffer` is the memory of the task. It is aligned to
  // kDiskBlock, also at its end, so a source may use it up to the end of the
  // last block that the task touches. Direct I/O needs that.

  // memory is short, and `buffer` may be null everywhere.
  virtual bool UsesBuffers() const { return true; }

  // Fills in the next task. Returns false if there is nothing left to do.
  virtual bool Next(Task& task, char* buffer) = 0;

  // Returns true if the task needs Fill() before its request.
  virtual bool NeedsFill(const Task& /*task*/) const { return false; }
  // Puts the payload of the task into the buffer, and completes the request if
  // Next() couldn't. `control` is a connection for requests that this takes.
  virtual void Fill(Task& /*task*/, char* /*buffer*/,
                    S3Connection& /*control*/) {}

  // Handles the end of an attempt of the request, whatever came of it: also if
  // another one follows, or if the run ends in the meantime. So this sees every
  // answer of the server. A request that was still running when the run ended
  // has an empty response, which Classify() calls unclear. Comes before
  // Finish(), Tolerate() or Abandoned().
  virtual void AttemptEnded(const Task& /*task*/,
                            const S3Response& /*response*/) {}

  // Handles a request that succeeded and whose payload moved. Returns what the
  // task still needs.
  virtual FinishAction Finish(Task& /*task*/, const S3Response& /*response*/,
                              char* /*buffer*/) {
    return FinishAction::kComplete;
  }
  // Takes the payload out of the buffer, and does whatever else has to follow
  // the request. `control` is the same as for Fill().
  virtual void Drain(Task& /*task*/, char* /*buffer*/,
                     S3Connection& /*control*/) {}

  // Handles a request that failed for good. Returns false if that has to end
  // the run.
  virtual bool Tolerate(const Task& /*task*/, const S3Response& /*response*/,
                        const std::string& /*problem*/) {
    return false;
  }

  // Handles the end of a run that doesn't know what became of this task: the
  // server may have done what it asks for, completely or not. No other call for
  // this task follows.
  virtual void Abandoned(const Task& /*task*/) {}

  // Returns how many files are done, for the progress while the run goes on.
  virtual size_t files_done() const { return 0; }
  // Returns true if everything was transferred and finished.
  virtual bool IsComplete() const { return false; }

 protected:
  Source() = default;
};

}  // namespace verbs3

#endif  // VERBS3_SOURCE_H_
