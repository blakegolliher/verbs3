// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "upload.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "cancel.h"
#include "engine.h"
#include "file_upload.h"
#include "local_files.h"
#include "multipart.h"
#include "plan.h"
#include "progress.h"
#include "run_stats.h"
#include "s3_config.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "s3_url.h"
#include "session.h"
#include "source.h"
#include "transfer.h"
#include "util.h"

namespace verbs3 {
namespace {

// How long the cleanup after a failed upload may take, for all files together.
constexpr double kAbortSeconds = 60;

// How many small files are named to the user if nobody knows whether they are
// stored. After Ctrl-C there can be one for each request in flight.
constexpr size_t kMaxNamed = 10;

// Hands out the files part by part, in order. The way of a part:
// - Next() makes the FileUpload together with its first part.
// - Fill() reads the part from the file.
// - Finish() notes that it is stored.
// - Drain(), only for the last part, completes the multipart upload if there is
//   one, destroys the FileUpload, and counts the file as uploaded.
//
// A FileUpload that still exists after an error is unfinished business, and
// CleanUp() takes care of it.
class UploadSource : public Source {
 public:
  // `files` must outlive this.
  UploadSource(const FileSet* files, const S3Url& to, uint64_t part_size)
      : files_(files),
        to_(to),
        part_size_(part_size),
        uploads_(files->files().size()) {}
  UploadSource(const UploadSource&) = delete;
  UploadSource& operator=(const UploadSource&) = delete;

  bool Next(Task& task, char* buffer) override;
  bool NeedsFill(const Task& /*task*/) const override { return true; }
  void Fill(Task& task, char* buffer, S3Connection& control) override;
  FinishAction Finish(Task& task, const S3Response& response,
                      char* buffer) override;
  void Drain(Task& task, char* buffer, S3Connection& control) override;
  void Abandoned(const Task& task) override;
  size_t files_done() const override { return files_done_; }
  bool IsComplete() const override { return files_done_ == uploads_.size(); }

  // Leaves the bucket in order after an error or Ctrl-C, and tells the user
  // about every object that isn't what it should be:
  // - Nobody knows whether it is stored.
  // - It is stored, or may be, but its file has changed meanwhile.
  // - It isn't stored, but its parts are. They get deleted.
  // `shown` is the error that the user gets to see anyway, so this doesn't say
  // the same again. Doesn't throw, so that this error stays the one that
  // counts.
  void CleanUp(const S3Config& s3, const std::string& shown) const noexcept;

 private:
  // These do the three parts of CleanUp().
  void ReportDoubts() const noexcept;
  void ReportChanges(const std::string& shown) const noexcept;
  void AbortUnfinished(const S3Config& s3) const noexcept;
  // Aborts one multipart upload, and tells the user what became of it. Opens
  // the connection if there is none yet.
  void Abort(const FileUpload& upload, const S3Config& s3,
             std::unique_ptr<S3Connection>& connection) const noexcept;

  const FileSet* const files_;
  const S3Url to_;  // The key is the beginning of every key.
  const uint64_t part_size_;

  // Guards next_file_ and next_part_, which are what Next() hands out: the
  // index of the file, and its part.
  std::mutex mutex_;
  size_t next_file_ = 0;
  uint32_t next_part_ = 0;

  // By the index of the file. Null before and after its upload. Next() makes
  // one before it hands out a part, and then only the slots with its parts use
  // it.
  std::vector<std::unique_ptr<FileUpload>> uploads_;
  std::atomic<size_t> files_done_{0};
};

bool UploadSource::Next(Task& task, char* /*buffer*/) {
  const std::lock_guard lock(mutex_);
  if (next_file_ == uploads_.size()) {
    return false;
  }
  const LocalFile& file = files_->files()[next_file_];
  const uint32_t part_count = PartCount(file.state.size, part_size_);
  if (next_part_ == 0) {
    uploads_[next_file_] =
        std::make_unique<FileUpload>(files_, &file, to_, part_count);
  }
  task.item = next_file_;
  task.part = next_part_;
  task.offset = task.part * part_size_;
  task.size = std::min(part_size_, file.state.size - task.offset);
  task.direction = Direction::kUpload;
  task.request.method = "PUT";
  task.request.bucket = to_.bucket;
  task.request.key = uploads_[next_file_]->key();
  ++next_part_;
  if (next_part_ == part_count) {
    next_part_ = 0;
    ++next_file_;
  }
  return true;
}

void UploadSource::Fill(Task& task, char* buffer, S3Connection& control) {
  FileUpload& upload = *uploads_[task.item];
  upload.Begin(control);
  if (upload.has_several_parts()) {
    task.request.query = {{"partNumber", std::to_string(task.part + 1)},
                          {"uploadId", upload.upload_id()}};
  }
  if (upload.Read(task, buffer, control)) {
    upload.EndRead();
  }
}

FinishAction UploadSource::Finish(Task& task, const S3Response& response,
                                  char* /*buffer*/) {
  FileUpload& upload = *uploads_[task.item];
  const bool was_last = upload.EndPart(task.part, response.Header("etag"));
  return was_last ? FinishAction::kDrain : FinishAction::kComplete;
}

void UploadSource::Drain(Task& task, char* /*buffer*/, S3Connection& control) {
  std::unique_ptr<FileUpload>& upload = uploads_[task.item];
  if (upload->has_several_parts()) {
    upload->Complete(control);
  }
  // If this throws, CleanUp() still has to see the upload: the run may already
  // have another failure, and only one of them reaches the user by itself.
  upload->CheckAfterUpload();
  upload.reset();
  ++files_done_;
}

void UploadSource::Abandoned(const Task& task) {
  uploads_[task.item]->AbandonPart();
}

void UploadSource::CleanUp(const S3Config& s3,
                           const std::string& shown) const noexcept {
  ReportDoubts();
  ReportChanges(shown);
  AbortUnfinished(s3);
}

void UploadSource::ReportDoubts() const noexcept {
  size_t small_files = 0;
  for (const std::unique_ptr<FileUpload>& upload : uploads_) {
    if (!upload || upload->object_state() != ObjectState::kUnknown) {
      continue;
    }
    // Those with several parts are all named: nobody else knows their IDs.
    if (!upload->has_several_parts()) {
      ++small_files;
      if (small_files > kMaxNamed) {
        continue;
      }
    }
    upload->PrintDoubt();
  }
  if (small_files > kMaxNamed) {
    std::fprintf(stderr, "verbs3: the same goes for %zu more uploads\n",
                 small_files - kMaxNamed);
  }
}

void UploadSource::ReportChanges(const std::string& shown) const noexcept {
  for (const std::unique_ptr<FileUpload>& upload : uploads_) {
    if (!upload || upload->object_state() == ObjectState::kNotStored) {
      continue;
    }
    try {
      upload->CheckAfterUpload();
    } catch (const std::exception& e) {
      if (e.what() != shown) {
        std::fprintf(stderr, "verbs3: %s\n", e.what());
      }
    }
  }
}

void UploadSource::AbortUnfinished(const S3Config& s3) const noexcept {
  std::unique_ptr<S3Connection> connection;
  for (const std::unique_ptr<FileUpload>& upload : uploads_) {
    if (upload && !upload->upload_id().empty() &&
        upload->object_state() == ObjectState::kNotStored) {
      Abort(*upload, s3, connection);
    }
  }
}

void UploadSource::Abort(
    const FileUpload& upload, const S3Config& s3,
    std::unique_ptr<S3Connection>& connection) const noexcept {
  const char* const key = upload.key().c_str();
  const char* const id = upload.upload_id().c_str();
  // Each upload has to be tried, so a failure must not leave this function.
  try {
    if (!connection) {
      // Unlike those of the engine, this one goes on after Ctrl-C.
      connection = std::make_unique<S3Connection>(&s3, /*index=*/0);
      connection->CancelAt(Now() + kAbortSeconds);
    }
    AbortUpload(*connection, to_.bucket, upload.key(), upload.upload_id());
    std::fprintf(stderr, "verbs3: aborted the unfinished upload of %s\n", key);
  } catch (const std::exception& e) {
    std::fprintf(
        stderr,
        "verbs3: could NOT abort the upload of s3://%s/%s, upload ID %s: %s\n",
        to_.bucket.c_str(), key, id, e.what());
  }
}

}  // namespace

RunStats UploadFiles(const Session& session, const FileSet& files,
                     const S3Url& to) {
  const double start = Now();
  std::vector<uint64_t> sizes;
  sizes.reserve(files.files().size());
  for (const LocalFile& file : files.files()) {
    sizes.push_back(file.state.size);
  }
  const Workload workload = DivideIntoParts(session.options(), sizes);
  Engine engine(&session.s3(), EngineConfigFor(session, workload),
                session.rdma());
  PrintSetup(session, engine, Now() - start);

  UploadSource source(&files, to, workload.part_size);
  try {
    const TransferTotals totals = {.verb = "Uploading",
                                   .total_bytes = workload.bytes,
                                   .total_files = sizes.size()};
    return RunTransfer(session, engine, source, totals);
  } catch (const std::exception& e) {
    std::printf("\n");  // Ends the line with the progress.
    source.CleanUp(session.s3(), /*shown=*/e.what());
    throw;
  }
}

void AskAfterUpload(const std::function<void()>& ask) {
  try {
    ask();
  } catch (const Interrupted&) {
    throw Interrupted(". Everything was uploaded, but it is not verified.");
  } catch (const Error& e) {
    throw Error(
        std::string("everything was uploaded, but it is not verified: ") +
        e.what());
  }
}

}  // namespace verbs3
