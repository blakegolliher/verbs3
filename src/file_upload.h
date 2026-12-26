// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The upload of one file, which goes through these steps:
//
//   Begin()             opens the file, and starts a multipart upload if the
//                       file needs several parts
//   Read(), EndRead()   for every part. After the last one, the file still has
//                       to be the same.
//   EndPart()           for every part that the server has stored
//   Complete()          makes one object of the parts, if there are several
//   CheckAfterUpload()  the file still has to be the same, again
//
// If the run ends earlier, object_state() says what is left to do.
#ifndef VERBS3_FILE_UPLOAD_H_
#define VERBS3_FILE_UPLOAD_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <string>
#include <vector>

#include "local_files.h"
#include "s3_connection.h"
#include "s3_url.h"
#include "source.h"

namespace verbs3 {

// What is known about the object of a file.
enum class ObjectState {
  // Our upload has made none. If there are parts, they have to be deleted.
  kNotStored,
  // The server may have stored it, or may still do so. The user has to look, so
  // nothing may be deleted.
  kUnknown,
  // Only CheckAfterUpload() is left.
  kStored,
};

// One file while it is being uploaded. Several slots work on it at the same
// time, and its parts can end in any order. So EndRead() and EndPart() count
// down, and whoever gets to 0 does what has to happen once, after all others.
// That needs no lock: the countdown is atomic, so the last one sees everything
// that the others did before they counted, and none of them touches it
// afterwards.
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
  // first slot that comes here does this for all. If it fails, nobody tries it
  // again, because the server may have started an upload without telling.
  // Throws Error, the same one for all.
  void Begin(S3Connection& control);

  // Reads the part of the task. Returns false if `control` was cancelled before
  // the end, and doesn't use it for anything else. Throws Error.
  bool Read(const Task& task, char* buffer, const S3Connection& control) const;
  // Notes that a part was read. The last one makes sure that the file didn't
  // change in the meantime, because then the object could be a mix, and closes
  // it. Throws Error.
  void EndRead();
  // Makes sure that the file still didn't change now that its object is stored,
  // or may be. Otherwise the object can have the old contents and still be
  // newer than the change, and `sync --skip-unchanged` would skip the file from
  // then on. Throws Error, which tells the user the way out.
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
  // What only the first Begin() does. Throws Error.
  void BeginOnce(S3Connection& control);
  // Reads at least one byte, unless the file ends before `offset`. Returns how
  // many there were. Throws Error.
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

  // Lets one slot after the other through Begin(). The first one sets all of
  // these, and the size of etags_. After its own Begin(), a slot can read them
  // without the lock.
  std::mutex begin_mutex_;
  bool has_begun_ = false;
  std::exception_ptr begin_failure_;
  OpenedFile opened_;
  std::string upload_id_;
  // By the index of the part. Each slot writes only that of its own part.
  std::vector<std::string> etags_;

  std::atomic<uint32_t> parts_left_to_read_;
  std::atomic<uint32_t> parts_left_to_finish_;
  // Changes only at the end of the last part, or of the only one.
  ObjectState object_state_ = ObjectState::kNotStored;
};

}  // namespace verbs3

#endif  // VERBS3_FILE_UPLOAD_H_
