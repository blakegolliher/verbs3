// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What cp does when the disk fails: it names the file and the cause, and leaves
// what was at the destination as it was.  W11.05
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "cancel.h"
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
  struct Case {
    const char* function;
    int working_calls;
    const char* message;
  };
  for (const Case& c : {
           Case{"openat", 0, "cannot open "},
           Case{"openat", 1, "cannot open "},  // when the upload starts
           Case{"pread", 0, "cannot read "},
           Case{"fstat", 0, "cannot read "},
           Case{"fstat", 1, "cannot read "},
           Case{"fstat", 2, "cannot read "},  // after the last part
       }) {
    Fixture fixture;
    fixture.store().Put("object", "older version");
    FailFileCalls(c.function, EIO, c.working_calls);
    EXPECT_ERROR(fixture.Upload(),
                 c.message + fixture.file().string() + ": Input/output error");
    StopFileFailures();
    EXPECT(FailedFileCalls() > 0);
    EXPECT_EQ(fixture.store().objects().at("object"), "older version");
    EXPECT_EQ(fixture.store().open_uploads(), 0u);
  }
}

// Not every filesystem can do direct I/O.
TEST(WorksWithoutDirectIo) {
  Fixture fixture;
  FailFileCalls("fcntl", EINVAL, 1);
  fixture.Upload();
  EXPECT(FailedFileCalls() > 0);
  EXPECT(fixture.store().objects().at("object") == fixture.data());

  fixture.store().Put("object", std::string(kSize, 'n'));
  FailFileCalls("fcntl", EINVAL, 1);
  fixture.Download();
  EXPECT(FailedFileCalls() > 0);
  EXPECT(ReadFile(fixture.file()) == std::string(kSize, 'n'));
}

TEST(DownloadsNameTheErrorAndKeepTheOldFile) {
  struct Case {
    const char* function;
    int error;
    const char* message;
  };
  for (const Case& c : {
           Case{"openat", EACCES, "Permission denied"},
           Case{"fcntl", EIO, "cannot choose direct I/O"},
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

// W10.03: Ctrl-C while the last data goes to the disk still keeps the file from
// getting its final name. Once it has that name, the download is a success.
TEST(InterruptCountsUntilTheFileIsPublished) {
  const auto interrupt = [] {
    interrupted = true;
    usleep(100000);  // the engine needs some time to notice it
  };
  Fixture fixture;
  const std::string object(kPart, 'n');
  fixture.store().Put("object", object);

  BeforeFileCall("fsync", interrupt);
  EXPECT_ERROR(fixture.Download(), "interrupted");
  EXPECT(ReadFile(fixture.file()) == fixture.data());
  EXPECT_EQ(fixture.FilesInDirectory(), 1u);
  interrupted = false;

  BeforeFileCall("rename", interrupt);
  const std::string output =
      testing::OutputOf([&fixture] { fixture.Download(); });
  EXPECT(ReadFile(fixture.file()) == object);
  EXPECT(output.find("Downloaded " + HumanBytes(kPart)) != std::string::npos);
  interrupted = false;
}

// W11: a download replaces its destination. A device or a pipe would be gone.
TEST(OnlyFilesAreReplaced) {
  Fixture fixture;
  fixture.store().Put("object", "data");
  const fs::path pipe = fixture.file().parent_path() / "pipe";
  EXPECT_EQ(mkfifo(pipe.c_str(), 0600), 0);
  EXPECT_ERROR(fixture.Copy("s3://bucket/object", pipe), "not a regular file");
  EXPECT(fs::is_fifo(pipe));
  EXPECT(fixture.store().log().empty());
}

// W02: there is nothing in an empty file that RDMA could move
TEST(EmptyFilesClaimNoTransport) {
  Fixture fixture;
  fixture.store().Put("object", "");
  const std::string output =
      testing::OutputOf([&fixture] { fixture.Download(); });
  EXPECT(output.find("Downloaded an empty file") != std::string::npos);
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
