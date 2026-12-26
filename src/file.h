// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Files and directories: access by descriptor, and what is at a path. Which
// files an upload consists of is decided in local_files.h.
#ifndef VERBS3_FILE_H_
#define VERBS3_FILE_H_

#include <dirent.h>
#include <sys/types.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "util.h"

namespace verbs3 {

// Owns an open file descriptor, or none.
class FileDescriptor {
 public:
  FileDescriptor() = default;
  explicit FileDescriptor(int descriptor) : descriptor_(descriptor) {}
  FileDescriptor(const FileDescriptor&) = delete;
  FileDescriptor& operator=(const FileDescriptor&) = delete;
  FileDescriptor(FileDescriptor&& other) noexcept
      : descriptor_(other.Release()) {}
  FileDescriptor& operator=(FileDescriptor&& other) noexcept {
    if (this != &other) {
      Close();
      descriptor_ = other.Release();
    }
    return *this;
  }
  ~FileDescriptor() { Close(); }

  bool is_open() const { return descriptor_ >= 0; }
  int get() const { return descriptor_; }
  // Returns the descriptor and gives up the ownership.
  int Release();
  // Closes the descriptor, if there is one.
  void Close();

 private:
  // -1 if there is none.
  int descriptor_ = -1;
};

// Opens `name` relative to an open directory, or to the working directory if
// `directory` is AT_FDCWD. If that fails, the result isn't open, and errno says
// why.
FileDescriptor OpenAt(int directory, const std::string& name, int flags,
                      mode_t mode = 0);

// Direct disk I/O takes only memory, sizes and offsets that are aligned to
// this.
inline constexpr uint64_t kDiskBlock = 4096;
// The most that one call reads or writes, so that Ctrl-C doesn't have to wait
// long.
inline constexpr uint64_t kDiskChunk = 1 * kMib;

// Makes reads and writes bypass the page cache, if the filesystem can do that.
// They need aligned memory and offsets from then on. `path` is for the error
// message. Throws Error.
void UseDirectIo(const FileDescriptor& file, const std::string& path);

// Reads the names in a directory, in no particular order and without "." and
// "..".
class DirectoryReader {
 public:
  // Takes the ownership of the directory, which must be open for reading.
  // `path` is for error messages. Throws Error.
  DirectoryReader(FileDescriptor directory, const std::string& path);
  DirectoryReader(const DirectoryReader&) = delete;
  DirectoryReader& operator=(const DirectoryReader&) = delete;

  // Returns the next name, or nothing at the end. Throws Error.
  std::optional<std::string> Next();
  // Returns the directory, to open what Next() returned relative to it.
  int descriptor() const { return dirfd(stream_.get()); }

 private:
  struct CloseStream {
    void operator()(DIR* stream) const { closedir(stream); }
  };

  std::string path_;
  // Last, because it takes the directory over: if an earlier member failed
  // after that, both the stream and the caller's descriptor would close it.
  std::unique_ptr<DIR, CloseStream> stream_;
};

// Returns the names in the directory at `path`, sorted. There are none if there
// is no such directory. Throws Error if it can't be read.
std::vector<std::string> NamesIn(const std::string& path);

// What can be at a path.
enum class PathType { kMissing, kRegularFile, kDirectory, kOther };
// Returns what is at `path`, after following symlinks. Throws Error if that is
// impossible to say.
PathType TypeOf(const std::string& path);

// Returns `directory`/`name`, with one slash in between.
std::string JoinPath(const std::string& directory, const std::string& name);
// Returns what follows the last slash.
std::string BaseName(const std::string& path);

}  // namespace verbs3

#endif  // VERBS3_FILE_H_
