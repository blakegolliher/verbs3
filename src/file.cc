// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "file.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "util.h"

namespace verbs3 {

int FileDescriptor::Release() { return std::exchange(descriptor_, -1); }

void FileDescriptor::Close() {
  if (is_open()) {
    close(Release());
  }
}

FileDescriptor OpenAt(int directory, const std::string& name, int flags,
                      mode_t mode) {
  return FileDescriptor(
      openat(directory, name.c_str(), flags | O_CLOEXEC, mode));
}

void UseDirectIo(const FileDescriptor& file, const std::string& path) {
  // Not a flag of openat(): if the filesystem can't do it, such as tmpfs before
  // Linux 6.6, openat() creates the file, fails nevertheless, and so gets in
  // the way of a second attempt.
  const int flags = fcntl(file.get(), F_GETFL);
  if (flags < 0 ||
      (fcntl(file.get(), F_SETFL, flags | O_DIRECT) != 0 && errno != EINVAL)) {
    ThrowSystemError(errno, "cannot choose direct I/O for " + path);
  }
}

DirectoryReader::DirectoryReader(FileDescriptor directory,
                                 const std::string& path)
    : stream_(fdopendir(directory.get())), path_(path) {
  if (!stream_) {
    ThrowSystemError(errno, "cannot read " + path_);
  }
  directory.Release();  // The stream owns it now.
}

std::optional<std::string> DirectoryReader::Next() {
  while (true) {
    errno = 0;  // readdir() returns null at the end and after an error.
    const dirent* const entry = readdir(stream_.get());
    if (entry == nullptr && errno != 0) {
      ThrowSystemError(errno, "cannot read " + path_);
    }
    if (entry == nullptr) {
      return std::nullopt;
    }
    std::string name = entry->d_name;
    if (name != "." && name != "..") {
      return name;
    }
  }
}

std::vector<std::string> NamesIn(const std::string& path) {
  std::vector<std::string> names;
  if (TypeOf(path) != PathType::kDirectory) {
    return names;
  }
  FileDescriptor directory = OpenAt(AT_FDCWD, path, O_RDONLY | O_DIRECTORY);
  if (!directory.is_open()) {
    ThrowSystemError(errno, "cannot read " + path);
  }
  DirectoryReader reader(std::move(directory), path);
  while (const std::optional<std::string> name = reader.Next()) {
    names.push_back(*name);
  }
  std::sort(names.begin(), names.end());
  return names;
}

PathType TypeOf(const std::string& path) {
  struct stat status{};
  if (stat(path.c_str(), &status) != 0) {
    if (errno == ENOENT || errno == ENOTDIR) {
      return PathType::kMissing;
    }
    ThrowSystemError(errno, "cannot read " + path);
  }
  if (S_ISREG(status.st_mode)) {
    return PathType::kRegularFile;
  }
  return S_ISDIR(status.st_mode) ? PathType::kDirectory : PathType::kOther;
}

std::string JoinPath(const std::string& directory, const std::string& name) {
  return directory.ends_with('/') ? directory + name : directory + "/" + name;
}

std::string BaseName(const std::string& path) {
  return path.substr(path.rfind('/') + 1);  // npos + 1 is 0.
}

}  // namespace verbs3
