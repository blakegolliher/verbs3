// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "local_files.h"

#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <filesystem>

#include "cancel.h"
#include "util.h"

namespace verbs3 {

namespace fs = std::filesystem;

static bool Same(const timespec& a, const timespec& b) {
  return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}

bool FileState::SameContent(const FileState& other) const {
  return size == other.size && Same(modified, other.modified);
}

bool FileState::operator==(const FileState& other) const {
  return SameContent(other) && Same(changed, other.changed) &&
         device == other.device && inode == other.inode;
}

static FileState StateOf(const struct stat& st) {
  return {static_cast<uint64_t>(st.st_size), st.st_mtim, st.st_ctim, st.st_dev,
          st.st_ino};
}

FileState StateOf(const std::string& path) {
  struct stat st{};
  if (stat(path.c_str(), &st)) {
    ThrowSystemError(errno, "cannot read " + path);
  }
  return StateOf(st);
}

FileState StateOf(int fd, const std::string& path) {
  struct stat st{};
  if (fstat(fd, &st)) {
    ThrowSystemError(errno, "cannot read " + path);
  }
  return StateOf(st);
}

LocalFile* FileSet::Find(const std::string& name) {
  const auto found =
      std::lower_bound(files.begin(), files.end(), name,
                       [](const LocalFile& f, const std::string& wanted) {
                         return f.name < wanted;
                       });
  return found != files.end() && found->name == name ? &*found : nullptr;
}

Directory ReadDirectory(const std::string& path) {
  Directory result;
  const fs::path root = path;
  result.content.directory = (root / "").string();
  for (const auto& entry : fs::recursive_directory_iterator(root)) {
    ThrowIfInterrupted();
    const std::string name = entry.path().lexically_relative(root).string();
    if (entry.is_symlink()) {
      result.skipped.push_back(name + " (symlink)");
    } else if (entry.is_regular_file()) {
      result.content.files.push_back({name, StateOf(entry.path().string())});
    } else if (!entry.is_directory()) {
      result.skipped.push_back(name + " (not a regular file)");
    } else if (fs::is_empty(entry.path())) {
      result.skipped.push_back(name + " (empty directory)");
    }
  }
  std::sort(
      result.content.files.begin(), result.content.files.end(),
      [](const LocalFile& a, const LocalFile& b) { return a.name < b.name; });
  return result;
}

}  // namespace verbs3
