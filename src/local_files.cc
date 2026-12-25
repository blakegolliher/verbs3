// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "local_files.h"

#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cancel.h"
#include "file.h"
#include "util.h"

namespace verbs3 {
namespace {

// Returns true if both are the same moment.
bool SameTime(const timespec& left, const timespec& right) {
  return left.tv_sec == right.tv_sec && left.tv_nsec == right.tv_nsec;
}

// Returns what matters of the status here.
FileState StateFrom(const struct stat& status) {
  return {.size = static_cast<uint64_t>(status.st_size),
          .modified = status.st_mtim,
          .changed = status.st_ctim,
          .device = status.st_dev,
          .inode = status.st_ino};
}

}  // namespace

bool SameContent(const FileState& left, const FileState& right) {
  return left.device == right.device && left.inode == right.inode &&
         left.size == right.size && SameTime(left.modified, right.modified);
}

bool operator==(const FileState& left, const FileState& right) {
  return SameContent(left, right) && SameTime(left.changed, right.changed);
}

FileState StateOf(const FileDescriptor& file, const std::string& path) {
  struct stat status{};
  if (fstat(file.get(), &status) != 0) {
    ThrowSystemError(errno, "cannot read " + path);
  }
  if (!S_ISREG(status.st_mode)) {
    throw Error(path + " is not a regular file any more");
  }
  return StateFrom(status);
}

FileSet FileSet::OfFile(const std::string& path) {
  FileSet set(path);
  const FileDescriptor file = OpenAt(AT_FDCWD, path, O_PATH);
  if (!file.is_open()) {
    ThrowSystemError(errno, "cannot open " + path);
  }
  set.files_.push_back({.name = "", .state = StateOf(file, path)});
  return set;
}

FileSet FileSet::OfDirectory(const std::string& path) {
  FileSet set(JoinPath(path, ""));
  set.root_ = OpenAt(AT_FDCWD, path, O_PATH | O_DIRECTORY);
  if (!set.root_.is_open()) {
    ThrowSystemError(errno, "cannot open " + path);
  }
  // Not recursive, so only one of them is open at a time, however deep they
  // are.
  std::vector<std::string> unread = {""};
  while (!unread.empty()) {
    const std::string directory = std::move(unread.back());
    unread.pop_back();
    for (std::string& below : set.AddDirectory(directory)) {
      unread.push_back(std::move(below));
    }
  }
  std::sort(set.files_.begin(), set.files_.end(),
            [](const LocalFile& left, const LocalFile& right) {
              return left.name < right.name;
            });
  std::sort(set.skipped_.begin(), set.skipped_.end());
  return set;
}

std::vector<std::string> FileSet::AddDirectory(const std::string& directory) {
  const std::string prefix = directory.empty() ? "" : directory + "/";
  DirectoryReader reader(OpenWithoutLinks(directory.empty() ? "." : directory,
                                          O_RDONLY | O_DIRECTORY),
                         path_ + directory);
  std::vector<std::string> below;
  bool is_empty = true;
  while (const std::optional<std::string> entry = reader.Next()) {
    ThrowIfInterrupted();
    is_empty = false;
    const std::string name = prefix + *entry;
    struct stat status{};
    if (fstatat(reader.descriptor(), entry->c_str(), &status,
                AT_SYMLINK_NOFOLLOW) != 0) {
      ThrowSystemError(errno, "cannot read " + path_ + name);
    }
    if (S_ISREG(status.st_mode)) {
      files_.push_back({.name = name, .state = StateFrom(status)});
    } else if (S_ISDIR(status.st_mode)) {
      below.push_back(name);
    } else if (S_ISLNK(status.st_mode)) {
      skipped_.push_back(name + " (symlink)");
    } else {
      skipped_.push_back(name + " (not a regular file)");
    }
  }
  if (is_empty && !directory.empty()) {
    skipped_.push_back(directory + " (empty directory)");
  }
  return below;
}

std::optional<size_t> FileSet::IndexOf(std::string_view name) const {
  const auto found =
      std::lower_bound(files_.begin(), files_.end(), name,
                       [](const LocalFile& file, std::string_view wanted) {
                         return file.name < wanted;
                       });
  if (found == files_.end() || found->name != name) {
    return std::nullopt;
  }
  return static_cast<size_t>(found - files_.begin());
}

FileDescriptor FileSet::OpenWithoutLinks(const std::string& name,
                                         int flags) const {
  // This goes component by component, because O_NOFOLLOW only cares about the
  // last one. openat2() can do it in one call, but not before Linux 5.6.
  FileDescriptor directory;  // Open unless it is root_.
  const auto open_next = [&](const std::string& component, int with_flags) {
    return OpenAt(directory.is_open() ? directory.get() : root_.get(),
                  component, with_flags | O_NOFOLLOW);
  };
  size_t begin = 0;
  for (size_t slash = name.find('/'); slash != std::string::npos;
       slash = name.find('/', begin)) {
    directory =
        open_next(name.substr(begin, slash - begin), O_PATH | O_DIRECTORY);
    if (!directory.is_open()) {
      if (errno == ENOTDIR || errno == ELOOP) {
        throw Error(path_ + name +
                    " can't be reached any more, because one of its "
                    "directories was replaced");
      }
      ThrowSystemError(errno, "cannot open " + path_ + name);
    }
    begin = slash + 1;
  }
  FileDescriptor file = open_next(name.substr(begin), flags);
  if (!file.is_open()) {
    if (errno == ELOOP) {  // It is a symlink.
      throw Error(path_ + name + " is not a regular file any more");
    }
    ThrowSystemError(errno, "cannot open " + path_ + name);
  }
  return file;
}

FileDescriptor FileSet::Open(const LocalFile& file) const {
  const std::string path = PathOf(file);
  // O_NONBLOCK means nothing for regular files. Without it, a pipe that took
  // the place of one would block us until somebody writes to it.
  constexpr int kFlags = O_RDONLY | O_NONBLOCK;
  FileDescriptor opened = root_.is_open() ? OpenWithoutLinks(file.name, kFlags)
                                          : OpenAt(AT_FDCWD, path, kFlags);
  if (!opened.is_open()) {
    ThrowSystemError(errno, "cannot open " + path);
  }
  if (!SameContent(StateOf(opened, path), file.state)) {
    throw Error(path + " changed before it was uploaded");
  }
  UseDirectIo(opened, path);
  return opened;
}

size_t FileSet::RemoveUnchanged(const std::vector<bool>& can_skip) {
  std::vector<LocalFile> rest;
  for (size_t i = 0; i < files_.size(); ++i) {
    ThrowIfInterrupted();
    LocalFile& file = files_[i];
    const FileState current =
        StateOf(OpenWithoutLinks(file.name, O_PATH), PathOf(file));
    if (can_skip[i] && current == file.state) {
      continue;
    }
    file.state = current;
    rest.push_back(std::move(file));
  }
  const size_t removed = files_.size() - rest.size();
  files_ = std::move(rest);
  return removed;
}

}  // namespace verbs3
