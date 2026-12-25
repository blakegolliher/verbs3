// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "upload.h"

#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cinttypes>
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
#include "file.h"
#include "local_files.h"
#include "options.h"
#include "plan.h"
#include "progress.h"
#include "run_stats.h"
#include "s3_config.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "s3_operations.h"
#include "s3_url.h"
#include "session.h"
#include "source.h"
#include "transfer.h"
#include "util.h"

namespace verbs3 {
namespace {

// How long the cleanup after a failed upload may take, for all files together.
constexpr double kAbortSeconds = 60;

// How many objects in doubt are named to the user.
constexpr size_t kMaxNamed = 10;

// One file while it is being uploaded. Several slots work on it at the same
// time, and its parts can end in any order. So each function that ends a part
// counts down, and whoever gets to 0 does what has to happen once, after all
// others. That needs no lock: the countdown is atomic, so the last one sees
// everything that the others did before they counted, and none of them touches
// it afterwards.
class FileUpload {
 public:
  // `files` must outlive this, and `file` belongs to it.
  FileUpload(const FileSet* files, const LocalFile* file, const S3Url& to,
             uint32_t part_count)
      : files_(files),
        file_(file),
        path_(files->PathOf(*file)),
        bucket_(to.bucket),
        key_(to.key + file->name),
        part_count_(part_count),
        parts_left_to_read_(part_count),
        parts_left_to_finish_(part_count) {}
  FileUpload(const FileUpload&) = delete;
  FileUpload& operator=(const FileUpload&) = delete;

  const std::string& key() const { return key_; }
  bool has_several_parts() const { return part_count_ > 1; }
  // Empty if there is only one part, or before Begin().
  const std::string& upload_id() const { return upload_id_; }
  // Returns true if nobody knows whether the multipart upload was completed.
  bool outcome_unknown() const { return outcome_unknown_; }

  // Opens the file and, if it has several parts, starts a multipart upload. The
  // first slot that comes here does this for all. Throws Error.
  void Begin(S3Connection& control);

  // Reads the part of the task. Returns false if cancelled before the end.
  // Throws Error.
  bool Read(const Task& task, char* buffer, const S3Connection& control) const;
  // Notes that a part was read. The last one makes sure that the file didn't
  // change in the meantime, because then the object could be a mix, and closes
  // it. Throws Error.
  void EndRead();

  // Notes that the server stored a part. Returns true if it was the last one.
  // Throws Error if the upload can't be completed with this ETag.
  bool EndPart(uint32_t part, const std::string& etag);
  // Makes one object of all parts. Only for several, after the last one. Throws
  // Error, or OutcomeUnknown.
  void Complete(S3Connection& control);

 private:
  const FileSet* const files_;
  const LocalFile* const file_;
  const std::string path_;
  const std::string bucket_;
  const std::string key_;
  const uint32_t part_count_;

  // Lets only one Begin() at a time look at descriptor_ and upload_id_, and set
  // them and the size of etags_. After its own Begin(), a slot can read them
  // without it.
  std::mutex begin_mutex_;
  FileDescriptor descriptor_;
  std::string upload_id_;
  // By the index of the part. Each slot writes only that of its own part.
  std::vector<std::string> etags_;

  std::atomic<uint32_t> parts_left_to_read_;
  std::atomic<uint32_t> parts_left_to_finish_;
  std::atomic<bool> outcome_unknown_{false};
};

void FileUpload::Begin(S3Connection& control) {
  const std::lock_guard lock(begin_mutex_);
  if (!descriptor_.is_open()) {
    descriptor_ = files_->Open(*file_);
  }
  if (has_several_parts() && upload_id_.empty()) {
    etags_.resize(part_count_);
    upload_id_ = CreateUpload(control, bucket_, key_);
  }
}

bool FileUpload::Read(const Task& task, char* buffer,
                      const S3Connection& control) const {
  size_t done = 0;
  while (done < task.size) {
    if (control.Cancelled()) {
      return false;
    }
    // Direct I/O needs whole blocks, also at the end of the file.
    const size_t wanted =
        RoundUp(std::min(kDiskChunk, task.size - done), kDiskBlock);
    const ssize_t count = pread(descriptor_.get(), buffer + done, wanted,
                                static_cast<off_t>(task.offset + done));
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count < 0) {
      ThrowSystemError(errno, "cannot read " + path_);
    }
    if (count == 0) {
      throw Error(path_ + " got shorter while it was being uploaded");
    }
    done += static_cast<size_t>(count);
  }
  return true;
}

void FileUpload::EndRead() {
  if (--parts_left_to_read_ > 0) {
    return;
  }
  if (!SameContent(StateOf(descriptor_, path_), file_->state)) {
    throw Error(path_ + " changed while it was being uploaded");
  }
  descriptor_.Close();
}

bool FileUpload::EndPart(uint32_t part, const std::string& etag) {
  if (has_several_parts()) {
    if (etag.empty()) {
      throw Error(StrFormat("the server stored part %" PRIu32
                            " of s3://%s/%s, but sent no ETag, so the upload "
                            "can't be completed",
                            part + 1, bucket_.c_str(), key_.c_str()));
    }
    etags_[part] = etag;
  }
  return --parts_left_to_finish_ == 0;
}

void FileUpload::Complete(S3Connection& control) {
  try {
    CompleteUpload(control, bucket_, key_, upload_id_, etags_);
  } catch (const OutcomeUnknown&) {
    outcome_unknown_ = true;
    throw;
  }
}

// Hands out the files part by part, in order. The way of a part:
// - Next() makes the FileUpload together with its first part.
// - Fill() reads the part from the file.
// - Finish() notes that it is stored. If it was the last one of several, its
//   Drain() completes the multipart upload.
// - EndFile() counts the file as uploaded and destroys the FileUpload. What
//   still exists after an error has to be aborted.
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

  // ---- After an error or Ctrl-C ----
  //
  // These don't throw, so that this error stays the one that the user sees at
  // the end.

  // Names the objects that may be stored or not.
  void ReportInDoubt() const noexcept;
  // Aborts every multipart upload that isn't complete.
  void AbortUnfinished(const S3Config& s3) const noexcept;

 private:
  // Counts the file with this index as uploaded.
  void EndFile(size_t index);
  // Aborts one multipart upload, and tells the user what became of it. Opens
  // the connection if there is none yet.
  void Abort(const FileUpload& upload, const S3Config& s3,
             std::unique_ptr<S3Connection>& connection) const noexcept;

  const FileSet* const files_;
  const S3Url to_;  // The key is the beginning of every key.
  const uint64_t part_size_;

  // Guards next_file_, next_part_ and files_in_doubt_.
  std::mutex mutex_;
  // What Next() hands out: the index of the file, and its part.
  size_t next_file_ = 0;
  uint32_t next_part_ = 0;
  // The indexes of files with one part, whose request had no clear result.
  std::vector<size_t> files_in_doubt_;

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
  task.transfer = Transfer::kUpload;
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
  if (!was_last) {
    return FinishAction::kComplete;
  }
  if (upload.has_several_parts()) {
    return FinishAction::kDrain;
  }
  EndFile(task.item);
  return FinishAction::kComplete;
}

void UploadSource::Drain(Task& task, char* /*buffer*/, S3Connection& control) {
  uploads_[task.item]->Complete(control);
  EndFile(task.item);
}

void UploadSource::EndFile(size_t index) {
  uploads_[index].reset();
  ++files_done_;
}

void UploadSource::Abandoned(const Task& task) {
  // If a file has several parts, it doesn't matter what became of one of them:
  // no object has it before Complete().
  if (!uploads_[task.item]->has_several_parts()) {
    const std::lock_guard lock(mutex_);
    files_in_doubt_.push_back(task.item);
  }
}

void UploadSource::ReportInDoubt() const noexcept {
  const size_t named = std::min(files_in_doubt_.size(), kMaxNamed);
  for (size_t i = 0; i < named; ++i) {
    std::fprintf(stderr,
                 "verbs3: it is unknown whether the upload of s3://%s/%s "
                 "succeeded. Check the object before you use it.\n",
                 to_.bucket.c_str(),
                 uploads_[files_in_doubt_[i]]->key().c_str());
  }
  if (files_in_doubt_.size() > named) {
    std::fprintf(stderr, "verbs3: the same goes for %zu more uploads\n",
                 files_in_doubt_.size() - named);
  }
}

void UploadSource::AbortUnfinished(const S3Config& s3) const noexcept {
  std::unique_ptr<S3Connection> connection;
  for (const std::unique_ptr<FileUpload>& upload : uploads_) {
    if (!upload || upload->upload_id().empty()) {
      continue;
    }
    if (upload->outcome_unknown()) {
      std::fprintf(
          stderr, "verbs3: left the upload of s3://%s/%s alone, upload ID %s\n",
          to_.bucket.c_str(), upload->key().c_str(),
          upload->upload_id().c_str());
      continue;
    }
    Abort(*upload, s3, connection);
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

RunStats UploadFiles(const Options& options, const Session& session,
                     const FileSet& files, const S3Url& to) {
  const double start = Now();
  std::vector<uint64_t> sizes;
  sizes.reserve(files.files().size());
  for (const LocalFile& file : files.files()) {
    sizes.push_back(file.state.size);
  }
  const Workload workload = DivideIntoParts(options, sizes);
  Engine engine(&session.s3(), EngineConfigFor(options, session, workload),
                session.rdma());
  PrintSetup(options, session, engine, Now() - start);

  UploadSource source(&files, to, workload.part_size);
  try {
    const Progress progress = {.verb = "Uploading",
                               .total_bytes = workload.bytes,
                               .total_files = sizes.size()};
    return RunTransfer(options, session, engine, source, progress);
  } catch (...) {
    std::printf("\n");
    source.ReportInDoubt();
    source.AbortUnfinished(session.s3());
    throw;
  }
}

void VerifyUpload(const std::function<void()>& ask) {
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
