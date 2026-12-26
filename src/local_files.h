// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The files that an upload consists of.
#ifndef VERBS3_LOCAL_FILES_H_
#define VERBS3_LOCAL_FILES_H_

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "file.h"

namespace verbs3 {

// What tells whether somebody changed a file or put another one in its place.
struct FileState {
  uint64_t size = 0;
  timespec modified{};
  // Changes with everything about the file, also with its name or permissions.
  // Unlike `modified`, nobody can set it.
  timespec changed{};
  uint64_t device = 0;
  uint64_t inode = 0;
};

// Returns true if nothing at all happened to the file in between.
bool operator==(const FileState& left, const FileState& right);
// Returns true if this is still the same file, with the same size and
// modification time. Unlike the operator, it doesn't mind other changes, such
// as new permissions. It can't see that the content changed if a program set
// the time back afterwards.
bool SameFileSizeAndTime(const FileState& left, const FileState& right);

// A regular file of an upload. A directory can have millions of them, and most
// of them may be skipped. So this is small, and has no descriptor.
struct LocalFile {
  // Relative to the directory, or empty for the only file of the set.
  std::string name;
  // What the last look at the file found.
  FileState state;
};

// A file that is ready to be read.
struct OpenedFile {
  FileDescriptor descriptor;
  // The file's state before the first read.
  FileState state;
};

// The files of one upload: one that the user named, or everything below a
// directory that the user named.
//
// That name may be a symlink, or lead through some. Below the directory, no
// symlink is ever followed, whenever it got there: what the user didn't name
// must not end up in the bucket. For that, the directory stays open, and the
// way from there to a file is checked again each time.
//
// Several threads can call the const functions at the same time.
class FileSet {
 public:
  // Returns the set of only this file. Throws Error.
  static FileSet OfFile(const std::string& path);
  // Returns the set of all files below this directory. Throws Error or
  // Interrupted.
  static FileSet OfDirectory(const std::string& path);

  FileSet(FileSet&&) = default;
  FileSet& operator=(FileSet&&) = default;

  // Returns all files, sorted by name.
  const std::vector<LocalFile>& files() const { return files_; }
  // Returns the names of everything in the directory that isn't a regular file,
  // with the reason for the user, sorted.
  const std::vector<std::string>& skipped() const { return skipped_; }
  // Returns the path for messages. Use Open() to read the file.
  std::string PathOf(const LocalFile& file) const { return path_ + file.name; }
  // Returns the index in files(), or nothing if there is no such file.
  std::optional<size_t> IndexOf(std::string_view name) const;

  // Opens the file for reading with direct I/O, if possible. Throws Error if
  // it isn't the file that the last look found, or if its content changed
  // since.
  OpenedFile Open(const LocalFile& file) const;
  // Looks at what has the file's name now. Throws Error if there is no regular
  // file any more.
  FileState CurrentState(const LocalFile& file) const;

  // Only for a directory. Looks at every file again. Then removes those that
  // can be skipped, unless something happened to them since the last look.
  // `can_skip` has the same indexes as files(). Returns how many files that
  // were. Throws Error if one isn't a regular file any more, or Interrupted.
  size_t RemoveUnchanged(const std::vector<bool>& can_skip);

 private:
  explicit FileSet(const std::string& path) : path_(path) {}

  // Adds what is in the directory with this name, which is empty for the root.
  // Returns the names of the directories in it. Throws Error or Interrupted.
  std::vector<std::string> AddDirectory(const std::string& directory);
  // Opens the file, without following symlinks if there is a root_. Throws
  // Error.
  FileDescriptor OpenByName(const LocalFile& file, int flags) const;
  // Opens the file or directory without following symlinks below root_. Throws
  // Error.
  FileDescriptor OpenWithoutLinks(const std::string& name, int flags) const;

  // What comes before every name.
  std::string path_;
  // The directory, if it is one. Otherwise path_ is the path of the only file.
  FileDescriptor root_;
  std::vector<LocalFile> files_;
  std::vector<std::string> skipped_;
};

// Returns the state of an open file. Throws Error if it isn't a regular file.
// `path` is for the error message.
FileState StateOf(const FileDescriptor& file, const std::string& path);

}  // namespace verbs3

#endif  // VERBS3_LOCAL_FILES_H_
