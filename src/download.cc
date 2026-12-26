// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "download.h"

#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>

#include "cancel.h"
#include "engine.h"
#include "file.h"
#include "plan.h"
#include "progress.h"
#include "protocol.h"
#include "range.h"
#include "run_stats.h"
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

// Returns another path in the same directory, for the content of the file until
// it is complete.
std::string TemporaryPathFor(const std::string& final_path) {
  const std::string name = BaseName(final_path);
  uint64_t number = 0;
  FillRandom(&number, sizeof(number));
  const std::string ending = StrFormat(".verbs3-%016" PRIx64, number);
  // A name can have at most NAME_MAX bytes, and the final one may need them.
  return final_path.substr(0, final_path.size() - name.size()) +
         name.substr(0, NAME_MAX - ending.size()) + ending;
}

// A file that gets its final name only when it is complete. The destructor
// deletes it if it never came to that.
class TemporaryFile {
 public:
  // Throws Error if the file can't be created, or if the disk hasn't enough
  // space for `size` bytes. That is better than to find it out in the middle.
  TemporaryFile(const std::string& final_path, uint64_t size);
  TemporaryFile(const TemporaryFile&) = delete;
  TemporaryFile& operator=(const TemporaryFile&) = delete;
  ~TemporaryFile() {
    if (!published_) {
      unlink(path_.c_str());
    }
  }

  // Writes whole blocks of the disk. Returns false if `control` was cancelled
  // before the end, and doesn't use it for anything else. Any thread can call
  // this. Throws Error.
  bool Write(const char* data, size_t size, uint64_t offset,
             const S3Connection& control);
  // Cuts off what is behind the last byte, and gives the file its final name as
  // soon as all of it is on the disk. Does nothing if `control` was cancelled
  // before that. Throws Error.
  void Publish(const S3Connection& control);
  bool published() const { return published_; }

 private:
  // Reserves the space for the file, if the filesystem can do that. Throws
  // Error.
  void Reserve();

  const std::string final_path_;
  const std::string path_;
  const uint64_t size_;
  FileDescriptor descriptor_;
  std::atomic<bool> published_{false};
};

TemporaryFile::TemporaryFile(const std::string& final_path, uint64_t size)
    : final_path_(final_path),
      path_(TemporaryPathFor(final_path)),
      size_(size),
      descriptor_(OpenAt(AT_FDCWD, path_, O_RDWR | O_CREAT | O_EXCL, 0666)) {
  if (!descriptor_.is_open()) {
    ThrowSystemError(errno, "cannot open " + path_);
  }
  try {
    UseDirectIo(descriptor_, path_);
    Reserve();
  } catch (...) {
    unlink(path_.c_str());  // The destructor doesn't run then.
    throw;
  }
}

void TemporaryFile::Reserve() {
  if (size_ == 0) {
    return;
  }
  // Not posix_fallocate(): on a filesystem that can't reserve space, that
  // writes single bytes instead, which direct I/O refuses.
  while (fallocate(descriptor_.get(), /*mode=*/0, /*offset=*/0,
                   static_cast<off_t>(size_)) != 0) {
    const int error = errno;
    if (error == EOPNOTSUPP || error == ENOSYS) {
      return;  // Then Write() finds out whether there is enough space.
    }
    if (error != EINTR) {
      ThrowSystemError(
          error, "cannot reserve " + HumanBytes(size_) + " for " + final_path_);
    }
    ThrowIfInterrupted();
  }
}

bool TemporaryFile::Write(const char* data, size_t size, uint64_t offset,
                          const S3Connection& control) {
  size_t done = 0;
  while (done < size) {
    // The object may be entirely in memory by now, with much left to write.
    if (control.Cancelled()) {
      return false;
    }
    const ssize_t count = pwrite(descriptor_.get(), data + done,
                                 std::min(kDiskChunk, size - done),
                                 static_cast<off_t>(offset + done));
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      ThrowSystemError(count < 0 ? errno : ENOSPC, "cannot write " + path_);
    }
    done += static_cast<size_t>(count);
  }
  return true;
}

void TemporaryFile::Publish(const S3Connection& control) {
  if (ftruncate(descriptor_.get(), static_cast<off_t>(size_)) != 0 ||
      fsync(descriptor_.get()) != 0) {
    ThrowSystemError(errno, "cannot finish " + final_path_);
  }
  // This is the last chance, and that took a while.
  if (control.Cancelled()) {
    return;
  }
  if (rename(path_.c_str(), final_path_.c_str()) != 0) {
    ThrowSystemError(errno, "cannot finish " + final_path_);
  }
  published_ = true;
}

// Downloads one object, part by part. Finish() refuses parts of another
// version. The Drain() that ends last publishes the file, and only that makes
// the download a success.
class DownloadSource : public Source {
 public:
  // Creates the file under a temporary name. Throws Error.
  DownloadSource(const S3Url& from, const ObjectInfo& object,
                 const std::string& path, uint64_t part_size)
      : url_(from),
        object_(object),
        part_size_(part_size),
        part_count_(PartCount(object.size, part_size)),
        file_(path, object.size),
        parts_left_to_write_(part_count_) {}
  DownloadSource(const DownloadSource&) = delete;
  DownloadSource& operator=(const DownloadSource&) = delete;

  bool Next(Task& task, char* buffer) override;
  FinishAction Finish(Task& task, const S3Response& response,
                      char* buffer) override;
  void Drain(Task& task, char* buffer, S3Connection& control) override;
  size_t files_done() const override { return file_.published() ? 1 : 0; }
  bool IsComplete() const override { return file_.published(); }

 private:
  bool has_several_parts() const { return part_count_ > 1; }
  // Returns the part of the object that the task is for.
  ObjectRange RangeOf(const Task& task) const {
    return {task.offset, task.size, object_.size, object_.etag};
  }

  const S3Url url_;
  const ObjectInfo object_;  // As it was when the download started.
  const uint64_t part_size_;
  const uint32_t part_count_;
  TemporaryFile file_;
  std::atomic<uint64_t> next_part_{0};
  std::atomic<uint32_t> parts_left_to_write_;
};

bool DownloadSource::Next(Task& task, char* /*buffer*/) {
  const uint64_t part = next_part_++;
  if (part >= part_count_) {
    return false;
  }
  task.part = static_cast<uint32_t>(part);
  task.offset = part * part_size_;
  task.size = std::min(part_size_, object_.size - task.offset);
  task.direction = Direction::kDownload;
  task.request.method = "GET";
  task.request.bucket = url_.bucket;
  task.request.key = url_.key;
  if (has_several_parts()) {
    task.request.headers = RangeHeaders(RangeOf(task));
  }
  return true;
}

FinishAction DownloadSource::Finish(Task& task, const S3Response& response,
                                    char* /*buffer*/) {
  const Transport transport =
      UsesRdma(task.request) ? Transport::kRdma : Transport::kTcp;
  const std::string problem =
      has_several_parts() ? RangeProblem(RangeOf(task), response, transport)
                          : WholeDownloadProblem(object_, response, transport);
  if (!problem.empty()) {
    throw Error("GET " + FormatS3Url(url_.bucket, url_.key) + ": " + problem);
  }
  return FinishAction::kDrain;
}

void DownloadSource::Drain(Task& task, char* buffer, S3Connection& control) {
  // Direct I/O needs whole blocks. Publish() cuts off the surplus.
  const size_t padded_size = RoundUp(task.size, kDiskBlock);
  std::memset(buffer + task.size, 0, padded_size - task.size);
  if (!file_.Write(buffer, padded_size, task.offset, control)) {
    return;
  }
  // The countdown is atomic, so the last one comes after all other writes.
  if (--parts_left_to_write_ == 0) {
    file_.Publish(control);
  }
}

// Throws Error if several requests could return parts of different versions of
// the object.
void RequireOneVersion(const S3Url& url, const ObjectInfo& object,
                       uint64_t part_size) {
  if (object.size <= part_size || IdentifiesVersion(object.etag)) {
    return;
  }
  const std::string advice =
      object.size <= kMaxTokenBytes
          ? ". Download it in one request, with --part-size " +
                std::to_string(object.size)
          : ", and it is too large for one request";
  throw Error("the server gives no strong ETag for " +
              FormatS3Url(url.bucket, url.key) +
              ", so several requests could return parts of different versions "
              "of it" +
              advice);
}

}  // namespace

RunStats DownloadObject(const Session& session, const S3Url& from,
                        const std::string& path) {
  const double start = Now();
  const std::optional<ObjectInfo> object =
      HeadObject(*OpenControlConnection(session), from.bucket, from.key);
  if (!object) {
    throw Error("no such object: " + FormatS3Url(from.bucket, from.key));
  }
  const Workload workload = DivideIntoParts(session.options(), {object->size});
  RequireOneVersion(from, *object, workload.part_size);
  Engine engine(&session.s3(), EngineConfigFor(session, workload),
                session.rdma());
  PrintSetup(session, engine, Now() - start);

  DownloadSource source(from, *object, path, workload.part_size);
  const TransferTotals totals = {
      .verb = "Downloading", .total_bytes = object->size, .total_files = 1};
  return RunTransfer(session, engine, source, totals);
}

}  // namespace verbs3
