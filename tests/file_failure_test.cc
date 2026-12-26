// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What cp does when the disk fails: it names the file and the cause, and leaves
// what was at the destination as it was. And what Ctrl-C does right before the
// end of a command.
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <climits>
#include <cstddef>
#include <ctime>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "cancel.h"
#include "cp.h"
#include "file.h"
#include "options.h"
#include "protocol.h"
#include "support/fake_home.h"
#include "support/fake_store.h"
#include "support/file_failures.h"
#include "support/temporary_directory.h"
#include "support/testing.h"
#include "sync.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr size_t kPart = 5 * kMib;
constexpr size_t kSize = 2 * kPart + 1000;
constexpr char kObject[] = "s3://bucket/object";

// A file of its own, and a store for the only object.
class Fixture {
 public:
  Fixture() {
    home_.SetKeys();
    directory().Write("file", data_);
  }
  Fixture(const Fixture&) = delete;
  Fixture& operator=(const Fixture&) = delete;

  const TemporaryDirectory& directory() const { return home_.directory(); }
  FakeStore& store() { return store_; }
  // Returns what the file contains at first.
  const std::string& data() const { return data_; }
  std::string FilePath() const { return directory().PathOf("file"); }
  std::string ReadFile() const { return directory().Read("file"); }
  std::string ReadObject() const { return store_.objects().at("object"); }

  void Copy(const std::string& from, const std::string& to) const {
    RunCp(MakeOptions(from, to));
  }
  void Upload() const { Copy(FilePath(), kObject); }
  void Download() const { Copy(kObject, FilePath()); }

  Options MakeOptions(const std::string& from, const std::string& to) const {
    Options options;
    options.arguments = {from, to};
    options.endpoints = "http://127.0.0.1:" + std::to_string(store_.port());
    options.transport = Transport::kTcp;
    options.threads = 1;
    options.concurrency = 3;
    options.part_size = kPart;
    return options;
  }

  // Returns true if nothing but the file is in the directory.
  bool HasNoOtherFiles() const {
    return directory().Names() == std::vector<std::string>{"file"};
  }

 private:
  const FakeHome home_;
  FakeStore store_;
  const std::string data_ = std::string(kSize, 'd');
};

TEST(UploadsNameTheErrorAndStoreNothing) {
  const struct {
    FileCall call;
    int working_calls;
    const char* message;
  } cases[] = {
      {FileCall::kOpenAt, 0, "cannot open "},
      // When the upload starts.
      {FileCall::kOpenAt, 1, "cannot open "},
      {FileCall::kPread, 0, "cannot read "},
      {FileCall::kFstat, 0, "cannot read "},
      {FileCall::kFstat, 1, "cannot read "},
      // After the last part.
      {FileCall::kFstat, 2, "cannot read "},
  };
  for (const auto& test_case : cases) {
    Fixture fixture;
    fixture.store().Put("object", "older version");
    FailFileCalls(test_case.call, EIO, test_case.working_calls);
    EXPECT_ERROR(fixture.Upload(), test_case.message + fixture.FilePath() +
                                       ": Input/output error");
    StopFileFailures();
    EXPECT(FailedFileCalls() > 0);
    EXPECT_EQ(fixture.ReadObject(), "older version");
    EXPECT_EQ(fixture.store().open_uploads(), 0U);
  }
}

// If nobody can tell whether the file is still the same, that is no success.
TEST(FileThatCannotBeCheckedAfterTheUploadIsReported) {
  Fixture fixture;
  FailFileCalls(FileCall::kFstat, EIO, /*working_calls=*/3);
  EXPECT_ERROR(fixture.Upload(),
               "cannot read " + fixture.FilePath() + ": Input/output error");
  StopFileFailures();
  EXPECT(FailedFileCalls() > 0);
  EXPECT(fixture.ReadObject() == fixture.data());
  EXPECT_EQ(fixture.store().open_uploads(), 0U);
}

// What comes behind a part would land behind its buffer, which can be the
// buffer of another request.
TEST(ShortReadsNeverGoBeyondTheirPart) {
  const Fixture fixture;
  ShortenReads(/*most=*/1'000'003, kPart);
  fixture.Upload();
  EXPECT_EQ(ReadsAcrossParts(), 0);
  EXPECT(fixture.ReadObject() == fixture.data());
}

TEST(ShortWritesAreContinued) {
  const Fixture fixture;
  const std::string file = fixture.directory().PathOf("copy");
  fixture.Upload();
  ShortenWrites(/*most=*/1'000'003);
  fixture.Copy(kObject, file);
  EXPECT(fixture.directory().Read("copy") == fixture.data());
}

// Not every filesystem can do direct I/O.
TEST(WorksWithoutDirectIo) {
  Fixture fixture;
  FailFileCalls(FileCall::kFcntl, EINVAL, /*working_calls=*/1);
  fixture.Upload();
  EXPECT(FailedFileCalls() > 0);
  EXPECT(fixture.ReadObject() == fixture.data());

  const std::string newer(kSize, 'n');
  fixture.store().Put("object", newer);
  FailFileCalls(FileCall::kFcntl, EINVAL, /*working_calls=*/1);
  fixture.Download();
  EXPECT(FailedFileCalls() > 0);
  EXPECT(fixture.ReadFile() == newer);
}

// Not every filesystem can reserve space for a file. NFS before version 4.2
// can't.
TEST(DownloadsWorkWithoutReservedSpace) {
  for (const int error : {EOPNOTSUPP, ENOSYS}) {
    Fixture fixture;
    const std::string newer(kSize, 'n');
    fixture.store().Put("object", newer);
    FailFileCalls(FileCall::kFallocate, error);
    fixture.Download();
    EXPECT(FailedFileCalls() > 0);
    EXPECT(fixture.ReadFile() == newer);
    EXPECT(fixture.HasNoOtherFiles());
  }
}

// It can be left from a program that was killed. In a container, the next one
// may have the same process ID.
TEST(DownloadsWorkNextToAnOldTemporaryFile) {
  Fixture fixture;
  fixture.store().Put("object", "data");
  const std::string old_name = "file.verbs3-" + std::to_string(getpid());
  fixture.directory().Write(old_name, "left over");
  fixture.Download();
  EXPECT_EQ(fixture.ReadFile(), "data");
  EXPECT_EQ(fixture.directory().Read(old_name), "left over");
}

// The name of the temporary file is longer than the final one, but no name can
// have more than 255 bytes.
TEST(DownloadsWorkWithTheLongestPossibleName) {
  Fixture fixture;
  fixture.store().Put("object", "data");
  const std::string name(NAME_MAX, 'x');
  fixture.Copy(kObject, fixture.directory().PathOf(name));
  EXPECT_EQ(fixture.directory().Read(name), "data");
  EXPECT_EQ(fixture.directory().Names().size(), 2U);
}

TEST(DirectoriesThatCannotBeReadAreNamed) {
  const TemporaryDirectory directory;
  FailFileCalls(FileCall::kOpenAt, EACCES);
  EXPECT_ERROR(NamesIn(directory.path()),
               "cannot read " + directory.path() + ": Permission denied");
}

// Whoever closes a descriptor for the second time can close a file that
// somebody else has opened in the meantime.
TEST(DirectoriesAreClosedExactlyOnce) {
  // Too long for a std::string without an allocation.
  const std::string path(100, 'x');
  const auto open = [](const char* name) {
    FileDescriptor opened = OpenAt(AT_FDCWD, name, O_RDONLY);
    EXPECT(opened.is_open());
    WatchDescriptor(opened.get());
    return opened;
  };
  {
    DirectoryReader reader(open("/"), path);
    EXPECT(reader.Next().has_value());
    EXPECT_EQ(TimesClosed(), 0);
  }
  EXPECT_EQ(TimesClosed(), 1);

  EXPECT_ERROR(DirectoryReader(open("/dev/null"), path),
               "cannot read " + path + ": Not a directory");
  EXPECT_EQ(TimesClosed(), 1);

  bool has_failed = false;
  FileDescriptor directory = open("/");
  try {
    FailNextAllocation();
    const DirectoryReader reader(std::move(directory), path);
  } catch (const std::bad_alloc&) {
    has_failed = true;
  }
  EXPECT(has_failed);
  EXPECT_EQ(TimesClosed(), 1);
}

TEST(DownloadsNameTheErrorAndKeepTheOldFile) {
  const struct {
    FileCall call;
    int error;
    const char* message;
  } cases[] = {
      {FileCall::kOpenAt, EACCES, "Permission denied"},
      {FileCall::kFcntl, EIO, "cannot choose direct I/O"},
      {FileCall::kFallocate, ENOSPC, "No space left on device"},
      {FileCall::kFallocate, EFBIG, "File too large"},
      {FileCall::kPwrite, EIO, "Input/output error"},
      {FileCall::kPwrite, ENOSPC, "No space left on device"},
      {FileCall::kFtruncate, EIO, "Input/output error"},
      {FileCall::kFsync, EIO, "Input/output error"},
      {FileCall::kRename, EXDEV, "Invalid cross-device link"},
  };
  for (const auto& test_case : cases) {
    Fixture fixture;
    fixture.store().Put("object", std::string(kSize, 'n'));
    FailFileCalls(test_case.call, test_case.error);
    errno = 0;  // An older error must not be what the message is made of.
    EXPECT_ERROR(fixture.Download(), test_case.message);
    EXPECT_ERROR(fixture.Download(), fixture.FilePath());
    StopFileFailures();
    EXPECT(FailedFileCalls() > 0);
    EXPECT(fixture.ReadFile() == fixture.data());
    EXPECT(fixture.HasNoOtherFiles());
  }
}

// Ctrl-C while the last data goes to the disk still keeps the file from
// getting its final name. Once it has that name, the download is a success.
TEST(InterruptCountsUntilTheFileIsPublished) {
  const auto interrupt = [] {
    interrupted = true;
    // The engine needs some time to notice it.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  };
  Fixture fixture;
  const std::string newer(kPart, 'n');
  fixture.store().Put("object", newer);

  BeforeFileCall(FileCall::kFsync, interrupt);
  EXPECT_ERROR(fixture.Download(), "interrupted");
  EXPECT(fixture.ReadFile() == fixture.data());
  EXPECT(fixture.HasNoOtherFiles());
  interrupted = false;

  BeforeFileCall(FileCall::kRename, interrupt);
  const std::string output =
      testing::OutputOf([&fixture] { fixture.Download(); });
  EXPECT(interrupted);
  EXPECT(fixture.ReadFile() == newer);
  EXPECT_CONTAINS(output, "Downloaded " + HumanBytes(kPart));
  interrupted = false;
}

// If there is nothing to upload, Ctrl-C counts until the end.
TEST(InterruptCountsAlsoIfEverythingIsSkipped) {
  Fixture fixture;
  fixture.store().Put("file", fixture.data());
  // Before the date that the store has for its objects.
  const timespec times[] = {{.tv_sec = 1, .tv_nsec = 0},
                            {.tv_sec = 1, .tv_nsec = 0}};
  EXPECT_EQ(utimensat(AT_FDCWD, fixture.FilePath().c_str(), times, 0), 0);
  Options options =
      fixture.MakeOptions(fixture.directory().path(), "s3://bucket/");
  options.skip_unchanged = true;
  const std::string output =
      testing::OutputOf([&options] { EXPECT_EQ(RunSync(options), 0); });
  EXPECT_CONTAINS(output, "Nothing to upload.");

  // After the listing, sync looks at each file once more, and there is only
  // one. So nothing else but the end follows.
  fixture.store().set_faults([](const StoreRequest& /*request*/) {
    BeforeFileCall(FileCall::kFstat, [] { interrupted = true; });
    return Fault();
  });
  EXPECT_ERROR(RunSync(options), "interrupted");
  EXPECT_EQ(fixture.store().Count("PUT"), 0U);
  interrupted = false;
}

// A download replaces its destination. A device or a pipe would be gone.
TEST(OnlyFilesAreReplaced) {
  Fixture fixture;
  fixture.store().Put("object", "data");
  fixture.directory().MakePipe("pipe");
  const std::string pipe = fixture.directory().PathOf("pipe");
  EXPECT_ERROR(fixture.Copy(kObject, pipe), "not a regular file");
  struct stat status{};
  EXPECT_EQ(lstat(pipe.c_str(), &status), 0);
  EXPECT(S_ISFIFO(status.st_mode));
  EXPECT(fixture.store().log().empty());
}

// There is nothing in an empty file that RDMA could move.
TEST(EmptyFilesClaimNoTransport) {
  Fixture fixture;
  fixture.store().Put("object", "");
  const std::string output =
      testing::OutputOf([&fixture] { fixture.Download(); });
  EXPECT_CONTAINS(output, "Downloaded an empty file");
}

TEST(InterruptedCallsAreRepeated) {
  Fixture fixture;
  FailFileCalls(FileCall::kPread, EINTR);
  fixture.Upload();
  EXPECT_EQ(FailedFileCalls(), 1);
  EXPECT(fixture.ReadObject() == fixture.data());

  const std::string newer(kSize, 'n');
  fixture.store().Put("object", newer);
  for (const FileCall call : {FileCall::kFallocate, FileCall::kPwrite}) {
    fixture.directory().Write("file", "older");
    FailFileCalls(call, EINTR);
    fixture.Download();
    EXPECT_EQ(FailedFileCalls(), 1);
    EXPECT(fixture.ReadFile() == newer);
  }
}

}  // namespace
}  // namespace verbs3
