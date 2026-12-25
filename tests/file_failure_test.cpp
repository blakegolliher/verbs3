// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What cp does when the disk fails: it names the file and the cause, and leaves
// what was at the destination as it was.  W11.05
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "commands.h"
#include "support/fake_store.h"
#include "support/file_failures.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

namespace fs = std::filesystem;

constexpr size_t kPart = 5 << 20;
constexpr size_t kSize = 2 * kPart + 1000;

std::string ReadFile(const fs::path& path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), {}};
}

// A directory of its own, and a store whose address is in the environment
class Fixture {
 public:
  Fixture() {
    char name[] = "/tmp/verbs3-test-XXXXXX";
    directory_ = mkdtemp(name);
    setenv("AWS_ACCESS_KEY_ID", "fake", 1);
    setenv("AWS_SECRET_ACCESS_KEY", "fake", 1);
    setenv("HOME", name, 1);
    std::ofstream(file(), std::ios::binary) << data_;
  }
  ~Fixture() { fs::remove_all(directory_); }

  fs::path file() const { return directory_ / "file"; }
  const std::string& data() const { return data_; }
  FakeStore& store() { return store_; }

  void Copy(const std::string& from, const std::string& to) {
    Options options;
    options.args = {from, to};
    options.endpoint = "http://127.0.0.1:" + std::to_string(store_.port());
    options.transport = Transport::kTcp;
    options.threads = 1;
    options.concurrency = 3;
    options.part_size = kPart;
    RunCp(options);
  }
  void Upload() { Copy(file(), "s3://bucket/object"); }
  void Download() { Copy("s3://bucket/object", file()); }

  size_t FilesInDirectory() const {
    return static_cast<size_t>(std::distance(fs::directory_iterator(directory_),
                                             fs::directory_iterator()));
  }

 private:
  FakeStore store_;
  fs::path directory_;
  const std::string data_ = std::string(kSize, 'd');
};

TEST(UploadsNameTheErrorAndStoreNothing) {
  for (const auto& [function, reason] :
       {std::pair("open", "cannot open "), std::pair("pread", "cannot read "),
        std::pair("fstat", "cannot read ")}) {
    Fixture fixture;
    fixture.store().Put("object", "older version");
    FailFileCalls(function, EIO);
    EXPECT_ERROR(fixture.Upload(),
                 reason + fixture.file().string() + ": Input/output error");
    StopFileFailures();
    EXPECT(FailedFileCalls() > 0);
    EXPECT_EQ(fixture.store().objects().at("object"), "older version");
    EXPECT_EQ(fixture.store().open_uploads(), 0u);
  }
}

TEST(DownloadsNameTheErrorAndKeepTheOldFile) {
  struct Case {
    const char* function;
    int error;
    const char* message;
  };
  for (const Case& c : {
           Case{"open", EACCES, "Permission denied"},
           Case{"posix_fallocate", ENOSPC, "No space left on device"},
           Case{"posix_fallocate", EFBIG, "File too large"},
           Case{"pwrite", EIO, "Input/output error"},
           Case{"pwrite", ENOSPC, "No space left on device"},
           Case{"ftruncate", EIO, "Input/output error"},
           Case{"fsync", EIO, "Input/output error"},
           Case{"rename", EXDEV, "Invalid cross-device link"},
       }) {
    Fixture fixture;
    fixture.store().Put("object", std::string(kSize, 'n'));
    FailFileCalls(c.function, c.error);
    errno = 0;
    EXPECT_ERROR(fixture.Download(), c.message);
    EXPECT_ERROR(fixture.Download(), fixture.file().string());
    StopFileFailures();
    EXPECT(FailedFileCalls() > 0);
    EXPECT(ReadFile(fixture.file()) == fixture.data());
    EXPECT_EQ(fixture.FilesInDirectory(), 1u);
  }
}

TEST(InterruptedCallsAreRepeated) {
  Fixture fixture;
  FailFileCalls("pread", EINTR);
  fixture.Upload();
  EXPECT_EQ(FailedFileCalls(), 1);
  EXPECT(fixture.store().objects().at("object") == fixture.data());

  fixture.store().Put("object", std::string(kSize, 'n'));
  FailFileCalls("pwrite", EINTR);
  fixture.Download();
  EXPECT_EQ(FailedFileCalls(), 1);
  EXPECT(ReadFile(fixture.file()) == std::string(kSize, 'n'));
}

}  // namespace
}  // namespace verbs3
