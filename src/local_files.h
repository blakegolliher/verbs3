// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The files of an upload, before anything is opened
#ifndef VERBS3_LOCAL_FILES_H_
#define VERBS3_LOCAL_FILES_H_

#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

namespace verbs3 {

// Everything that changes when somebody changes a file or puts another one in
// its place
struct FileState {
  uint64_t size = 0;
  timespec modified{};
  timespec changed{};  // unlike the time above, nobody can set this one
  uint64_t device = 0, inode = 0;

  // as far as size and time can tell
  bool SameContent(const FileState& other) const;
  bool operator==(const FileState& other) const;
};
// follows symlinks. Throws Error, like the next one.
FileState StateOf(const std::string& path);
FileState StateOf(int fd, const std::string& path);

// Small, because a directory can have millions of them, and most of them may be
// skipped
struct LocalFile {
  std::string name;
  FileState state;  // when somebody looked last
};

// Where the files come from and go to: from `directory` + name to the key
// `to.key` + name
struct FileSet {
  std::string directory;
  std::vector<LocalFile> files;  // sorted by name

  std::string PathOf(const LocalFile& f) const { return directory + f.name; }
  LocalFile* Find(const std::string& name);  // null: there is none
};

struct Directory {
  FileSet content;
  // everything that isn't a regular file, with the reason
  std::vector<std::string> skipped;
};
// Reads the whole tree, without following symlinks. Throws Error or
// Interrupted.
Directory ReadDirectory(const std::string& path);

}  // namespace verbs3

#endif  // VERBS3_LOCAL_FILES_H_
