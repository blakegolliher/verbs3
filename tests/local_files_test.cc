// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Which files an upload consists of, and what happens if they change before it
// opens them.
#include "local_files.h"

#include <fcntl.h>
#include <linux/capability.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <cstddef>
#include <ctime>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "file.h"
#include "support/privileges.h"
#include "support/temporary_directory.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

// Returns the first bytes of a file that may have been opened for direct I/O.
std::string ContentOf(const OpenedFile& file) {
  alignas(4096) char buffer[4096];  // Direct I/O needs this.
  const ssize_t size = read(file.descriptor.get(), buffer, sizeof(buffer));
  return {buffer, static_cast<size_t>(size < 0 ? 0 : size)};
}

// Returns "name name ...".
std::string NamesOf(const FileSet& set) {
  std::string names;
  for (const LocalFile& file : set.files()) {
    names += (names.empty() ? "" : " ") + file.name;
  }
  return names;
}

// Gives the file the times that `reference` has. The time of the last change of
// anything about it can't be set, so that still differs.
void CopyTimes(const std::string& reference, const std::string& path) {
  struct stat status{};
  EXPECT_EQ(stat(reference.c_str(), &status), 0);
  const timespec times[] = {status.st_atim, status.st_mtim};
  EXPECT_EQ(utimensat(AT_FDCWD, path.c_str(), times, 0), 0);
}

TEST(FindsRegularFilesInOrder) {
  const TemporaryDirectory directory;
  directory.Write("tree/b", "1");
  directory.Write("tree/a/deep/er", "2");
  directory.Write("tree/a.txt", "3");
  directory.Create("tree/empty/below");
  directory.Link("tree/link", "b");
  directory.Link("tree/linked directory", "a");
  directory.MakePipe("tree/pipe");
  for (const char* end : {"", "/"}) {  // It means the same.
    const FileSet set = FileSet::OfDirectory(directory.PathOf("tree") + end);
    EXPECT_EQ(NamesOf(set), "a.txt a/deep/er b");
    EXPECT(set.skipped() ==
           std::vector<std::string>(
               {"empty/below (empty directory)", "link (symlink)",
                "linked directory (symlink)", "pipe (not a regular file)"}));
    EXPECT_EQ(set.PathOf(set.files()[1]), directory.PathOf("tree/a/deep/er"));
    EXPECT_EQ(ContentOf(set.Open(set.files()[1])), "2");
    EXPECT_EQ(set.IndexOf("b").value_or(9), 2U);
    EXPECT(set.IndexOf("a") == std::nullopt);
    EXPECT(set.IndexOf("") == std::nullopt);
    EXPECT(set.IndexOf("z") == std::nullopt);
  }
}

// Every directory needs a descriptor while it is read, and processes have few.
TEST(ReadsDeepTrees) {
  const TemporaryDirectory directory;
  std::string name = "tree";
  for (int depth = 0; depth < 1500; ++depth) {
    name += "/d";
  }
  directory.Write(name + "/file", "deep");
  const FileSet set = FileSet::OfDirectory(directory.PathOf("tree"));
  EXPECT_EQ(set.files().size(), 1U);
  EXPECT_EQ(ContentOf(set.Open(set.files()[0])), "deep");
}

// The user named the link, so its target is what they mean.
TEST(FollowsTheLinkThatTheUserNamed) {
  const TemporaryDirectory directory;
  directory.Write("tree/file", "data");
  directory.Link("link to directory", "tree");
  directory.Link("link to file", "tree/file");
  const FileSet tree =
      FileSet::OfDirectory(directory.PathOf("link to directory"));
  EXPECT_EQ(ContentOf(tree.Open(tree.files()[0])), "data");
  const FileSet file = FileSet::OfFile(directory.PathOf("link to file"));
  EXPECT_EQ(file.PathOf(file.files()[0]), directory.PathOf("link to file"));
  EXPECT_EQ(ContentOf(file.Open(file.files()[0])), "data");
}

// Something that happens to "tree/deep/file" after the set was made.
struct Replacement {
  void (*replace)(const TemporaryDirectory&) = nullptr;
  // What is wrong with the file then.
  const char* reason = "";
};

constexpr char kNotRegular[] = "is not a regular file any more";
constexpr char kReplacedAbove[] = "one of its directories was replaced";

// The file is gone before each of these.
constexpr Replacement kInsteadOfTheFile[] = {
    {[](const TemporaryDirectory& directory) {
       directory.Link("tree/deep/file", directory.PathOf("outside/file"));
     },
     kNotRegular},
    {[](const TemporaryDirectory& directory) {
       directory.Link("tree/deep/file", "missing");
     },
     kNotRegular},
    {[](const TemporaryDirectory& directory) {
       directory.Create("tree/deep/file");
     },
     kNotRegular},
    {[](const TemporaryDirectory& directory) {
       directory.MakePipe("tree/deep/file");
     },
     kNotRegular},
    {[](const TemporaryDirectory& /*directory*/) {},
     "No such file or directory"},
};

constexpr Replacement kInsteadOfItsDirectory[] = {
    {[](const TemporaryDirectory& directory) {
       directory.Rename("tree/deep", "moved");
       directory.Link("tree/deep", directory.PathOf("outside"));
     },
     kReplacedAbove},
    // Even if the link leads to the same directory.
    {[](const TemporaryDirectory& directory) {
       directory.Rename("tree/deep", "moved");
       directory.Link("tree/deep", directory.PathOf("moved"));
     },
     kReplacedAbove},
    {[](const TemporaryDirectory& directory) {
       directory.Remove("tree/deep");
       directory.Write("tree/deep", "data");
     },
     kReplacedAbove},
};

// Changes a directory after it was read, and checks that its only file isn't
// opened any more, for this reason.
void ExpectRefusal(const std::function<void(const TemporaryDirectory&)>& change,
                   const std::string& reason) {
  const TemporaryDirectory directory;
  directory.Write("outside/file", "else");
  const std::string path = directory.Write("tree/deep/file", "data");
  FileSet set = FileSet::OfDirectory(directory.PathOf("tree"));
  change(directory);
  EXPECT_ERROR(set.Open(set.files()[0]), path);
  EXPECT_ERROR(set.Open(set.files()[0]), reason);
  EXPECT_ERROR(set.RemoveUnchanged({true}), path);
  EXPECT_ERROR(set.RemoveUnchanged({false}), reason);
}

// Whatever took the place of a file is found when it is looked at again, and
// also if that happens only right before it is opened.
TEST(RefusesWhatTookThePlaceOfAFile) {
  for (const Replacement& replacement : kInsteadOfTheFile) {
    ExpectRefusal(
        [&replacement](const TemporaryDirectory& directory) {
          directory.Remove("tree/deep/file");
          replacement.replace(directory);
        },
        replacement.reason);
  }
}

TEST(RefusesWhatTookThePlaceOfADirectory) {
  for (const Replacement& replacement : kInsteadOfItsDirectory) {
    ExpectRefusal(replacement.replace, replacement.reason);
  }
}

TEST(RefusesAnotherFileInThePlaceOfAFile) {
  for (const bool is_named_by_user : {false, true}) {
    const TemporaryDirectory directory;
    const std::string path = directory.Write("tree/file", "data");
    const std::string other = directory.Write("other", "DATA");
    CopyTimes(path, other);
    const FileSet set = is_named_by_user
                            ? FileSet::OfFile(path)
                            : FileSet::OfDirectory(directory.PathOf("tree"));
    directory.Rename("other", "tree/file");
    EXPECT_ERROR(set.Open(set.files()[0]),
                 path + " changed before it was uploaded");
  }
}

// The name of the directory may lead somewhere else by now.
TEST(StaysInTheDirectoryThatItRead) {
  const TemporaryDirectory directory;
  directory.Write("tree/file", "data");
  directory.Write("outside/file", "else");
  const FileSet set = FileSet::OfDirectory(directory.PathOf("tree"));
  directory.Rename("tree", "moved");
  directory.Link("tree", "outside");
  EXPECT_EQ(ContentOf(set.Open(set.files()[0])), "data");
}

TEST(RemovesOnlyWhatIsUnchanged) {
  const TemporaryDirectory directory;
  for (const char* name : {"changed", "needed", "same", "touched"}) {
    directory.Write("tree/" + std::string(name), "data");
  }
  FileSet set = FileSet::OfDirectory(directory.PathOf("tree"));
  const std::string touched = directory.PathOf("tree/touched");
  // Longer than the clock of the filesystem needs for a tick.
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  directory.Write("tree/changed", "new data");
  CopyTimes(touched, touched);
  EXPECT_EQ(set.RemoveUnchanged({true, false, true, true}), 1U);
  EXPECT_EQ(NamesOf(set), "changed needed touched");
  EXPECT_EQ(set.files()[0].state.size, 8U);
  // The set knows the new state now.
  EXPECT_EQ(ContentOf(set.Open(set.files()[0])), "new data");
  EXPECT_EQ(set.RemoveUnchanged({true, true, true}), 3U);
  EXPECT(set.files().empty());
}

TEST(NamesWhatItCannotRead) {
  const TemporaryDirectory directory;
  EXPECT_ERROR(FileSet::OfDirectory(directory.PathOf("missing")),
               directory.PathOf("missing") + ": No such file or directory");
  EXPECT_ERROR(FileSet::OfFile(directory.PathOf("missing")),
               directory.PathOf("missing") + ": No such file or directory");
  EXPECT_ERROR(FileSet::OfDirectory(directory.Write("file", "")),
               "Not a directory");
  // Otherwise root can read everything.
  DropPrivilege(CAP_DAC_OVERRIDE);
  DropPrivilege(CAP_DAC_READ_SEARCH);
  directory.Create("tree/closed");
  EXPECT_EQ(chmod(directory.PathOf("tree/closed").c_str(), 0), 0);
  EXPECT_ERROR(FileSet::OfDirectory(directory.PathOf("tree")),
               directory.PathOf("tree/closed") + ": Permission denied");
  EXPECT_EQ(chmod(directory.PathOf("tree/closed").c_str(), 0700), 0);
}

}  // namespace
}  // namespace verbs3
