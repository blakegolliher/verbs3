// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "support/temporary_directory.h"

#include <fcntl.h>
#include <ftw.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <ios>
#include <iterator>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include "file.h"
#include "util.h"

namespace verbs3 {
namespace {

void Check(bool ok, const std::string& what) {
  if (!ok) {
    ThrowSystemError(errno, what);
  }
}

int RemoveOne(const char* path, const struct stat*, int, FTW*) {
  return remove(path);
}

// Returns 0, or -1 and sets errno.
int RemoveTree(const std::string& path) {
  constexpr int kOpenDirectories = 16;
  return nftw(path.c_str(), RemoveOne, kOpenDirectories, FTW_DEPTH | FTW_PHYS);
}

}  // namespace

TemporaryDirectory::TemporaryDirectory() {
  char path[] = "/tmp/verbs3-test-XXXXXX";
  Check(mkdtemp(path) != nullptr, "cannot create a directory in /tmp");
  path_ = path;
}

TemporaryDirectory::~TemporaryDirectory() { RemoveTree(path_); }

std::string TemporaryDirectory::PathOf(std::string_view name) const {
  return path_ + "/" + std::string(name);
}

void TemporaryDirectory::Create(const std::string& name) const {
  for (size_t end = name.find('/');; end = name.find('/', end + 1)) {
    const std::string path = PathOf(name.substr(0, end));
    Check(mkdir(path.c_str(), 0777) == 0 || errno == EEXIST,
          "cannot create " + path);
    if (end == std::string::npos) {
      return;
    }
  }
}

std::string TemporaryDirectory::Write(const std::string& name,
                                      std::string_view content) const {
  if (const size_t slash = name.rfind('/'); slash != std::string::npos) {
    Create(name.substr(0, slash));
  }
  const std::string path = PathOf(name);
  std::ofstream file(path, std::ios::binary);
  file << content << std::flush;
  Check(file.good(), "cannot write " + path);
  return path;
}

std::string TemporaryDirectory::Read(const std::string& name) const {
  std::ifstream file(PathOf(name), std::ios::binary);
  Check(file.good(), "cannot read " + PathOf(name));
  return {std::istreambuf_iterator<char>(file), {}};
}

void TemporaryDirectory::Remove(const std::string& name) const {
  Check(RemoveTree(PathOf(name)) == 0, "cannot remove " + PathOf(name));
}

void TemporaryDirectory::Link(const std::string& name,
                              const std::string& target) const {
  Check(symlink(target.c_str(), PathOf(name).c_str()) == 0,
        "cannot link " + PathOf(name));
}

void TemporaryDirectory::Rename(const std::string& from,
                                const std::string& to) const {
  Check(rename(PathOf(from).c_str(), PathOf(to).c_str()) == 0,
        "cannot rename " + PathOf(from));
}

void TemporaryDirectory::MakePipe(const std::string& name) const {
  Check(mkfifo(PathOf(name).c_str(), 0600) == 0,
        "cannot create " + PathOf(name));
}

bool TemporaryDirectory::Contains(const std::string& name) const {
  struct stat status{};
  return lstat(PathOf(name).c_str(), &status) == 0;
}

std::vector<std::string> TemporaryDirectory::Names() const {
  DirectoryReader reader(OpenAt(AT_FDCWD, path_, O_RDONLY | O_DIRECTORY),
                         path_);
  std::vector<std::string> names;
  while (const std::optional<std::string> name = reader.Next()) {
    names.push_back(*name);
  }
  std::sort(names.begin(), names.end());
  return names;
}

}  // namespace verbs3
