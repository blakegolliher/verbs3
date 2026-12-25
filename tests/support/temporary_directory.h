// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_TESTS_SUPPORT_TEMPORARY_DIRECTORY_H_
#define VERBS3_TESTS_SUPPORT_TEMPORARY_DIRECTORY_H_

#include <string>
#include <string_view>
#include <vector>

namespace verbs3 {

// A new directory below /tmp, which the destructor removes with everything in
// it. Names are relative to it. The functions that create, change or read
// something throw Error if they can't.
class TemporaryDirectory {
 public:
  TemporaryDirectory();
  TemporaryDirectory(const TemporaryDirectory&) = delete;
  TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
  ~TemporaryDirectory();

  const std::string& path() const { return path_; }
  // Returns the path of what has this name. It doesn't have to exist.
  std::string PathOf(std::string_view name) const;

  // Creates the directory, and all above it that don't exist yet.
  void Create(const std::string& name) const;
  // Creates or replaces the file, and creates the directories above it. Returns
  // its path.
  std::string Write(const std::string& name, std::string_view content) const;
  std::string Read(const std::string& name) const;
  // Removes a file or a whole directory.
  void Remove(const std::string& name) const;
  // Makes `name` a symlink to `target`.
  void Link(const std::string& name, const std::string& target) const;
  void Rename(const std::string& from, const std::string& to) const;
  void MakePipe(const std::string& name) const;
  // Returns true if there is anything with this name, also a broken symlink.
  bool Contains(const std::string& name) const;
  // Returns the sorted names directly below the directory.
  std::vector<std::string> Names() const;

 private:
  std::string path_;
};

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_TEMPORARY_DIRECTORY_H_
