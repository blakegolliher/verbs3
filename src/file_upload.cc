// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "file_upload.h"

#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <mutex>
#include <string>

#include "file.h"
#include "local_files.h"
#include "multipart.h"
#include "plan.h"
#include "s3_connection.h"
#include "s3_url.h"
#include "source.h"
#include "transfer.h"
#include "util.h"

namespace verbs3 {

void FileUpload::Begin(S3Connection& control) {
  const std::lock_guard lock(begin_mutex_);
  if (!has_begun_) {
    has_begun_ = true;
    try {
      BeginOnce(control);
    } catch (...) {
      begin_failure_ = std::current_exception();
    }
  }
  if (begin_failure_) {
    std::rethrow_exception(begin_failure_);
  }
}

void FileUpload::BeginOnce(S3Connection& control) {
  opened_ = files_->Open(*file_);
  if (has_several_parts()) {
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

}  // namespace verbs3
