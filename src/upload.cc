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
#include <utility>
#include <vector>

#include "cancel.h"
#include "engine.h"
#include "file.h"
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

// How many files are named to the user, if the same thing happened to many.
constexpr size_t kMaxNamed = 10;

// What is known about the object of a file.
enum class ObjectState {
  // Our upload has not made one, and never will.
  kNotStored,
  // The server may have stored it, or may still do so.
  kUnknown,
  kStored,
};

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
  ObjectState object_state() const { return object_state_; }

  // Opens the file and, if it has several parts, starts a multipart upload. The
  // first slot that comes here does this for all. Throws Error.
  void Begin(S3Connection& control);

  // Reads the part of the task. Returns false if `control` was cancelled before
  // the end, and doesn't use it for anything else. Throws Error.
  bool Read(const Task& task, char* buffer, const S3Connection& control) const;
  // Notes that a part was read. The last one makes sure that the file didn't
  // change in the meantime, because then the object could be a mix, and closes
  // it. Throws Error.
  void EndRead();
  // Makes sure that the file still didn't change now that its object is stored,
  // or may be. Otherwise the object is newer than a change that it doesn't
  // have, and `sync --skip-unchanged` would skip the file from then on. Throws
  // Error, which tells the user the way out.
  void CheckAfterUpload() const;

  // Notes that the server stored a part. Returns true if it was the last one.
  // Throws Error if the upload can't be completed with this ETag.
  bool EndPart(uint32_t part, const std::string& etag);
  // Makes one object of all parts. Only for several, after the last one. Throws
  // Error, or OutcomeUnknown.
  void Complete(S3Connection& control);
  // Notes that nobody knows what became of a part.
  void AbandonPart();
  // Prints that nobody knows whether the object is stored.
  void PrintDoubt() const noexcept;

 private:
  // Reads at least one byte, unless the file ends before `offset`. Returns how
  // many it were. Throws Error.
  size_t ReadSome(char* buffer, size_t size, uint64_t offset) const;
  // Throws Error if there is data in a file that says it is empty, as those in
  // /proc do. The buffer is only for that.
  void RequireNoData(char* buffer) const;
  const FileSet* const files_;
  const LocalFile* const file_;
  const std::string path_;
  const std::string bucket_;
  const std::string key_;
  const uint32_t part_count_;

  // Lets only one Begin() at a time look at opened_ and upload_id_, and set
  // them and the size of etags_. After its own Begin(), a slot can read them
  // without it.
  std::mutex begin_mutex_;
  OpenedFile opened_;
  std::string upload_id_;
  // By the index of the part. Each slot writes only that of its own part.
  std::vector<std::string> etags_;

  std::atomic<uint32_t> parts_left_to_read_;
  std::atomic<uint32_t> parts_left_to_finish_;
  // Changes only at the end of the last part, or of the only one.
  ObjectState object_state_ = ObjectState::kNotStored;
};

void FileUpload::Begin(S3Connection& control) {
  const std::lock_guard lock(begin_mutex_);
  if (!opened_.descriptor.is_open()) {
    opened_ = files_->Open(*file_);
  }
  if (has_several_parts() && upload_id_.empty()) {
    etags_.resize(part_count_);
    upload_id_ = CreateUpload(control, bucket_, key_);
  }
}

bool FileUpload::Read(const Task& task, char* buffer,
                      const S3Connection& control) const {
  if (task.size == 0) {
    RequireNoData(buffer);
    return true;
  }
  // Direct I/O needs whole blocks, also at the end of the file.
  const size_t size = RoundUp(task.size, kDiskBlock);
  size_t done = 0;
  while (done < task.size) {
    if (control.Cancelled()) {
      return false;
    }
    // A read can return less than it could, and then `done` is anywhere in a
    // block. So the end has to be exact, not the size of each read.
    const size_t count = ReadSome(
        buffer + done, std::min(kDiskChunk, size - done), task.offset + done);
    if (count == 0) {
      throw Error(path_ + " got shorter while it was being uploaded");
    }
    done += count;
  }
  return true;
}

size_t FileUpload::ReadSome(char* buffer, size_t size, uint64_t offset) const {
  ssize_t count = 0;
  do {
    count = pread(opened_.descriptor.get(), buffer, size,
                  static_cast<off_t>(offset));
  } while (count < 0 && errno == EINTR);
  if (count < 0) {
    ThrowSystemError(errno, "cannot read " + path_);
  }
  return static_cast<size_t>(count);
}

void FileUpload::RequireNoData(char* buffer) const {
  if (ReadSome(buffer, kDiskBlock, /*offset=*/0) > 0) {
    throw Error(path_ +
                " has data, although its size says that it is empty. Copy it "
                "to another file first, and upload that");
  }
}

void FileUpload::EndRead() {
  if (--parts_left_to_read_ > 0) {
    return;
  }
  if (StateOf(opened_.descriptor, path_) != opened_.state) {
    throw Error(path_ + " changed while it was being uploaded");
  }
  opened_.descriptor.Close();
}

void FileUpload::CheckAfterUpload() const {
  // The name may lead to another file by now.
  if (files_->CurrentState(*file_) != opened_.state) {
    throw Error(path_ + " changed while it was being uploaded, and " +
                FormatS3Url(bucket_, key_) +
                " can have its previous contents now. Stop what writes to the "
                "file, and then upload it again: with cp, or with sync without "
                "--skip-unchanged, which can't see the difference");
  }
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
  } else {
    object_state_ = ObjectState::kStored;
  }
  return --parts_left_to_finish_ == 0;
}

void FileUpload::Complete(S3Connection& control) {
  try {
    CompleteUpload(control, bucket_, key_, upload_id_, etags_);
    object_state_ = ObjectState::kStored;
  } catch (const OutcomeUnknown&) {
    object_state_ = ObjectState::kUnknown;
    throw;
  }
}

void FileUpload::AbandonPart() {
  // If there are several, it doesn't matter what became of one of them: no
  // object has it before Complete().
  if (!has_several_parts()) {
    object_state_ = ObjectState::kUnknown;
  }
}

void FileUpload::PrintDoubt() const noexcept {
  std::fprintf(stderr,
               "verbs3: it is unknown whether the upload of s3://%s/%s ",
               bucket_.c_str(), key_.c_str());
  if (has_several_parts()) {
    std::fprintf(stderr,
                 "was completed, so it was left alone. Check the object before "
                 "you use it. The upload ID is %s\n",
                 upload_id_.c_str());
  } else {
    std::fprintf(stderr, "succeeded. Check the object before you use it.\n");
  }
}

// Prints how many files had the same problem as the last one that was named.
void PrintUnnamed(size_t count) noexcept {
  if (count > kMaxNamed) {
    std::fprintf(stderr, "verbs3: the same goes for %zu more uploads\n",
                 count - kMaxNamed);
  }
}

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
  // Doesn't throw, so that this error stays the one that the user sees at the
  // end.
  void CleanUp(const S3Config& s3) const noexcept;

 private:
  // These do the three parts of CleanUp().
  void ReportDoubts() const noexcept;
  void ReportChanges() const noexcept;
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
  // From here on, there is nothing left to abort.
  const std::unique_ptr<FileUpload> complete = std::move(upload);
  complete->CheckAfterUpload();
  ++files_done_;
}

void UploadSource::Abandoned(const Task& task) {
  uploads_[task.item]->AbandonPart();
}

void UploadSource::CleanUp(const S3Config& s3) const noexcept {
  ReportDoubts();
  ReportChanges();
  AbortUnfinished(s3);
}

void UploadSource::ReportDoubts() const noexcept {
  size_t count = 0;
  for (const std::unique_ptr<FileUpload>& upload : uploads_) {
    if (upload && upload->object_state() == ObjectState::kUnknown) {
      ++count;
      if (count <= kMaxNamed) {
        upload->PrintDoubt();
      }
    }
  }
  PrintUnnamed(count);
}

void UploadSource::ReportChanges() const noexcept {
  size_t count = 0;
  for (const std::unique_ptr<FileUpload>& upload : uploads_) {
    if (!upload || upload->object_state() == ObjectState::kNotStored) {
      continue;
    }
    // The run ended before Drain() could do this.
    try {
      upload->CheckAfterUpload();
    } catch (const std::exception& e) {
      ++count;
      if (count <= kMaxNamed) {
        std::fprintf(stderr, "verbs3: %s\n", e.what());
      }
    }
  }
  PrintUnnamed(count);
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
  } catch (...) {
    std::printf("\n");  // Ends the line with the progress.
    source.CleanUp(session.s3());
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
