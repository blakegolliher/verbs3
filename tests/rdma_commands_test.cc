// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The real commands over RDMA, from the options to the result, with a fake
// store and two fake NICs. Nothing here says how real NICs behave.
#include <sched.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "bench.h"
#include "cancel.h"
#include "check.h"
#include "cp.h"
#include "file.h"
#include "memory_limits.h"
#include "nic.h"
#include "options.h"
#include "protocol.h"
#include "rdma.h"
#include "s3_message.h"
#include "session.h"
#include "support/fake_home.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/fake_system.h"
#include "support/temporary_directory.h"
#include "support/testing.h"
#include "sync.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr size_t kPart = 5 * kMib;
constexpr size_t kSize = 2 * kPart + 1000;
constexpr char kObject[] = "s3://bucket/key";

// What the replacements below give to the program.
FakeNic* fake_nic = nullptr;
MemoryLimits memory_limits;

// The commands want an object of their own.
class SharedNic : public Rdma {
 public:
  std::unique_ptr<RdmaBuffer> RegisterBuffer(void* data,
                                             uint64_t size) override {
    return fake_nic->RegisterBuffer(data, size);
  }
  int Mtu(size_t nic_index) const override { return fake_nic->Mtu(nic_index); }
  std::string Describe() const override { return fake_nic->Describe(); }
};

}  // namespace

// These replace the functions of the program, see CMakeLists.txt.
std::unique_ptr<Rdma> OpenRdma(const std::vector<Nic>& /*nics*/,
                               const RdmaSettings& /*settings*/) {
  return std::make_unique<SharedNic>();
}
void RequireRdmaLibraries() {}
MemoryLimits CurrentMemoryLimits() { return memory_limits; }

namespace {

// Returns data in which no two blocks are the same, so that mixed up parts
// can't go unnoticed. The numbers are those of the example for rand() in the C
// standard.
std::string MakeData(size_t size, uint32_t seed) {
  std::string data(size, '\0');
  for (char& byte : data) {
    seed = seed * 1103515245 + 12345;
    byte = static_cast<char>(seed >> 16);
  }
  return data;
}

// A user with two NICs, and a store that both reach.
class Fixture {
 public:
  // `best_transport` is the best one that the store knows.
  explicit Fixture(Transport best_transport = Transport::kRdma)
      : store_(best_transport == Transport::kRdma ? &nic_ : nullptr) {
    home_.SetKeys();
    fake_nic = &nic_;
    memory_limits = {.available = 8192 * kMib, .lockable = UINT64_MAX};
    system_.AddGid("mlx5_0", 1, 3, "127.0.0.1", "ens0");
    system_.AddGid("mlx5_1", 1, 3, "127.0.0.2", "ens1");
  }
  Fixture(const Fixture&) = delete;
  Fixture& operator=(const Fixture&) = delete;

  FakeNic& nic() { return nic_; }
  FakeStore& store() { return store_; }
  const FakeSystem& system() const { return system_; }
  void SetNumaNode(const std::string& nic, const std::string& node) {
    system_.Set("class/infiniband/" + nic + "/device/numa_node", node);
  }
  const TemporaryDirectory& directory() const { return home_.directory(); }

  // Returns the options for a command with these arguments.
  Options MakeOptions(const std::vector<std::string>& arguments) const {
    Options options;
    options.arguments = arguments;
    options.endpoints = "http://127.0.0.1:" + std::to_string(store_.port());
    options.threads = 2;
    options.concurrency = 2;
    options.part_size = kPart;
    options.sysfs = system_.root();
    return options;
  }

 private:
  const FakeHome home_;
  FakeNic nic_;
  FakeStore store_;
  FakeSystem system_;
};

bool HasToken(const StoreRequest& request) {
  return request.headers.contains("x-amz-rdma-token");
}

// Returns true if this request moves the data of an object.
bool MovesData(const StoreRequest& request) {
  return request.method == "PUT" ||
         (request.method == "GET" && !request.key.empty() &&
          !request.Has("uploadId"));
}

// Checks that every request for data names a buffer, of the NIC that its
// connection uses, and has no data in its body. Returns how many went through
// the NIC with each address.
std::map<std::string, size_t> ExpectOnlyRdma(const FakeStore& store) {
  std::map<std::string, size_t> requests;
  for (const StoreRequest& request : store.log()) {
    EXPECT_EQ(HasToken(request), MovesData(request));
    if (!HasToken(request)) {
      continue;
    }
    const std::optional<TokenInfo> token =
        ParseToken(request.Header("x-amz-rdma-token"));
    EXPECT(token.has_value() && token->gid == GidOf(request.client));
    if (request.method == "PUT") {
      EXPECT_EQ(request.Header("content-length"), "0");
    }
    ++requests[request.client];
  }
  return requests;
}

// ---- cp and sync ----

// Runs the command, and checks that it claims to have used RDMA.
void CopyOverRdma(const Options& options) {
  const std::string output = testing::OutputOf([&options] { RunCp(options); });
  EXPECT_CONTAINS(output, " over RDMA\n");
}

// Uploads a file and downloads it again. `nics` is the option of the user.
void ExpectCopiesOverRdma(size_t size, const std::string& nics) {
  Fixture fixture;
  const std::string data = MakeData(size, /*seed=*/1);
  const std::string file = fixture.directory().Write("file", data);
  const std::string copy = fixture.directory().PathOf("copy");

  Options upload = fixture.MakeOptions({file, kObject});
  upload.nics = nics;
  CopyOverRdma(upload);
  EXPECT(fixture.store().objects().at("key") == data);

  Options download = fixture.MakeOptions({kObject, copy});
  download.nics = nics;
  CopyOverRdma(download);
  EXPECT(fixture.directory().Read("copy") == data);

  const size_t parts = size > kPart ? 3 : 1;
  const std::map<std::string, size_t> requests =
      ExpectOnlyRdma(fixture.store());
  size_t count = 0;
  for (const auto& [address, requests_of_nic] : requests) {
    count += requests_of_nic;
  }
  EXPECT_EQ(count, 2 * parts);
  EXPECT_EQ(requests.size(), !nics.empty() && parts > 1 ? 2U : 1U);
  EXPECT_EQ(fixture.nic().live_registrations(), 0U);
}

TEST(CopiesMoveAllDataByRdma) {
  for (const char* nics : {"", "mlx5_0,mlx5_1"}) {
    for (const size_t size : {size_t{1000}, kPart, kSize}) {
      ExpectCopiesOverRdma(size, nics);
    }
  }
}

TEST(SyncMovesAllDataByRdma) {
  Fixture fixture;
  const std::map<std::string, std::string> files = {
      {"small", MakeData(10, /*seed=*/1)},
      {"below/large", MakeData(kSize, /*seed=*/2)},
      {"below/other", MakeData(kPart, /*seed=*/3)}};
  std::map<std::string, std::string> expected;
  for (const auto& [name, data] : files) {
    fixture.directory().Write("tree/" + name, data);
    expected["x/" + name] = data;
  }
  RunSync(fixture.MakeOptions(
      {fixture.directory().PathOf("tree"), "s3://bucket/x/"}));
  EXPECT(fixture.store().objects() == expected);
  ExpectOnlyRdma(fixture.store());
}

// The empty body is the object then, not a sign that RDMA is missing.
TEST(EmptyFilesNeedNoRdma) {
  Fixture fixture;
  const std::string file = fixture.directory().Write("file", "");
  RunCp(fixture.MakeOptions({file, kObject}));
  EXPECT(fixture.store().objects().at("key").empty());
  RunCp(fixture.MakeOptions({kObject, fixture.directory().PathOf("copy")}));
  EXPECT_EQ(fixture.directory().Read("copy"), "");
  for (const StoreRequest& request : fixture.store().log()) {
    EXPECT(!HasToken(request));
  }
}

// Fails the first attempt of the request that moves the second part. All copies
// share what they have seen.
class SecondPartFails {
 public:
  explicit SecondPartFails(const Fault& fault) : fault_(fault) {}
  SecondPartFails(const SecondPartFails&) = default;
  SecondPartFails& operator=(const SecondPartFails&) = default;

  Fault operator()(const StoreRequest& request) {
    if (!MovesData(request) || !IsForSecondPart(request)) {
      return Fault{};
    }
    const std::lock_guard lock(seen_->mutex);
    seen_->tokens.push_back(request.Header("x-amz-rdma-token"));
    return seen_->tokens.size() == 1 ? fault_ : Fault{};
  }

  // Returns the tokens of all attempts.
  std::vector<std::string> tokens() const {
    const std::lock_guard lock(seen_->mutex);
    return seen_->tokens;
  }

 private:
  struct Seen {
    std::mutex mutex;
    // Guarded by the mutex.
    std::vector<std::string> tokens;
  };

  static bool IsForSecondPart(const StoreRequest& request) {
    return (request.Has("partNumber") &&
            request.query.at("partNumber") == "2") ||
           request.Header("range").starts_with("bytes=" +
                                               std::to_string(kPart));
  }

  Fault fault_;
  std::shared_ptr<Seen> seen_ = std::make_shared<Seen>();
};

// Copies a file while its second part fails once.
void ExpectSecondAttempt(Direction direction, const Fault& fault) {
  Fixture fixture;
  const std::string data = MakeData(kSize, /*seed=*/1);
  const std::string file = fixture.directory().PathOf("file");
  Options options;
  if (direction == Direction::kUpload) {
    fixture.directory().Write("file", data);
    options = fixture.MakeOptions({file, kObject});
  } else {
    fixture.store().Put("key", data);
    options = fixture.MakeOptions({kObject, file});
  }
  const SecondPartFails faults(fault);
  fixture.store().set_faults(faults);
  const std::string output = testing::OutputOf([&options] { RunCp(options); });
  EXPECT_CONTAINS(output, "1 request had to be retried");
  EXPECT(fixture.store().objects().at("key") == data);
  EXPECT(fixture.directory().Read("file") == data);
  // Old versions of libcurl can send the lost request again, with the old
  // token. Its answer doesn't count, see S3Connection::OnSend().
  const std::vector<std::string> tokens = faults.tokens();
  EXPECT_EQ(std::set(tokens.begin(), tokens.end()).size(), 2U);
  EXPECT(tokens.front() != tokens.back());
  ExpectOnlyRdma(fixture.store());
}

// Each attempt has a buffer of its own.
TEST(LostPartsAreMovedAgain) {
  Fault no_answer;
  no_answer.answer = false;
  Fault last_packet_lost;
  last_packet_lost.rdma_bytes = kPart - 4096;
  ExpectSecondAttempt(Direction::kUpload, no_answer);
  ExpectSecondAttempt(Direction::kDownload, no_answer);
  ExpectSecondAttempt(Direction::kDownload, last_packet_lost);
}

// No command goes on over HTTP by itself.
TEST(ServerWithoutRdmaIsRefused) {
  for (const size_t size : {size_t{1000}, kSize}) {
    Fixture fixture(Transport::kTcp);
    const std::string data = MakeData(size, /*seed=*/1);
    const std::string file = fixture.directory().Write("file", data);
    EXPECT_ERROR(RunCp(fixture.MakeOptions({file, kObject})),
                 "it ignored the RDMA token");
    EXPECT_EQ(fixture.store().open_uploads(), 0U);

    fixture.store().Put("key", data);
    const std::string copy = fixture.directory().PathOf("copy");
    EXPECT_ERROR(RunCp(fixture.MakeOptions({kObject, copy})),
                 "it ignored the RDMA token");
    EXPECT(!fixture.directory().Contains("copy"));
    EXPECT(fixture.store().Count("PUT") > 0);
    EXPECT(fixture.store().Count("GET") > 0);
    ExpectOnlyRdma(fixture.store());
  }
}

// ---- check ----

TEST(CheckSaysWhatItFound) {
  Fault refused;
  refused.apply = false;
  refused.reply = EmptyReply(403);
  Fault data_missing;
  data_missing.rdma_bytes = 0;
  const struct {
    const char* failing_method;
    Fault fault;
    int exit_code;
    const char* verdict;
    size_t objects_left;
  } cases[] = {
      {"none", Fault{}, 0, "RDMA works in both directions on all 2 paths.", 0},
      {"GET", data_missing, 1, "RDMA is NOT working.", 0},
      {"DELETE", refused, 1, "2 test objects could not be deleted", 2}};
  for (const auto& test_case : cases) {
    Fixture fixture;
    fixture.store().set_faults([&test_case](const StoreRequest& request) {
      const bool fails = request.method == test_case.failing_method &&
                         (HasToken(request) || request.method == "DELETE");
      return fails ? test_case.fault : Fault{};
    });
    Options options = fixture.MakeOptions({"s3://bucket/x/"});
    options.nics = "mlx5_0,mlx5_1";
    int exit_code = -1;
    const std::string output =
        testing::OutputOf([&] { exit_code = RunCheck(options); });
    EXPECT_EQ(exit_code, test_case.exit_code);
    EXPECT_CONTAINS(output, test_case.verdict);
    EXPECT_EQ(fixture.store().objects().size(), test_case.objects_left);
  }
}

// Even if everything works, the user has to see that somebody interrupted it.
TEST(CheckEndsWithCtrlC) {
  Fixture fixture;
  fixture.store().set_faults([](const StoreRequest& request) {
    if (request.method == "DELETE") {
      interrupted = true;
    }
    return Fault();
  });
  EXPECT_ERROR(RunCheck(fixture.MakeOptions({"s3://bucket/x/"})),
               "interrupted");
  EXPECT(fixture.store().objects().empty());
}

// Somebody can have chosen the CPUs, for example with taskset.
TEST(OnlyAllowedCpusAreUsed) {
  Fixture fixture;
  for (const char* nic : {"mlx5_0", "mlx5_1"}) {
    fixture.SetNumaNode(nic, "0");
  }
  cpu_set_t allowed;
  EXPECT_EQ(sched_getaffinity(/*pid=*/0, sizeof(allowed), &allowed), 0);
  size_t cpu = 0;
  while (!CPU_ISSET(cpu, &allowed)) {
    ++cpu;
  }
  CPU_ZERO(&allowed);
  CPU_SET(cpu, &allowed);
  EXPECT_EQ(sched_setaffinity(/*pid=*/0, sizeof(allowed), &allowed), 0);

  const Session session(fixture.MakeOptions({"s3://bucket/x/"}));
  cpu_set_t used;
  EXPECT_EQ(sched_getaffinity(/*pid=*/0, sizeof(used), &used), 0);
  EXPECT(CPU_EQUAL(&used, &allowed));
}

// ---- bench ----

// Leaves little memory that can be locked. Every request takes a while, so that
// a phase doesn't have too many of them.
void PrepareComparison(Fixture& fixture) {
  constexpr uint64_t kLimit = 16 * kMib;
  memory_limits.lockable = kLimit;
  fixture.nic().set_lock_limit(kLimit);
  fixture.store().set_faults([](const StoreRequest& /*request*/) {
    Fault slow;
    slow.delay = std::chrono::milliseconds(2);
    return slow;
  });
}

// Returns the options for a comparison of RDMA and TCP. 0 leaves the choice to
// verbs3.
Options MakeComparison(const Fixture& fixture, int threads, int concurrency) {
  Options options = fixture.MakeOptions({"s3://bucket/x/"});
  options.compare = true;
  options.part_size = 4096;
  options.warmup = 0.1;
  options.duration = 0.2;
  options.threads = threads;
  options.concurrency = concurrency;
  return options;
}

TEST(ComparisonThatNeedsTooMuchLockedMemoryIsRefused) {
  Fixture fixture;
  PrepareComparison(fixture);
  EXPECT_ERROR(
      RunBench(MakeComparison(fixture, /*threads=*/4, /*concurrency=*/4)),
      "for queues, but `ulimit -l` allows");
  EXPECT_EQ(fixture.store().Count("PUT"), 0U);
}

// The plan has to suit both transports, and the memory that is there.
TEST(ComparisonFitsIntoTheLockedMemory) {
  Fixture fixture;
  PrepareComparison(fixture);
  const Options options =
      MakeComparison(fixture, /*threads=*/0, /*concurrency=*/0);
  int exit_code = -1;
  const std::string output =
      testing::OutputOf([&] { exit_code = RunBench(options); });
  EXPECT_EQ(exit_code, 0);
  EXPECT_CONTAINS(output, "because `ulimit -l` allows only 16.0 MiB");
  EXPECT_CONTAINS(output, "RDMA PUT    RDMA GET     TCP PUT     TCP GET");
  EXPECT(fixture.store().objects().empty());

  // First everything has a token, then nothing.
  std::vector<bool> has_token;
  for (const StoreRequest& request : fixture.store().log()) {
    if (MovesData(request)) {
      has_token.push_back(HasToken(request));
    }
  }
  EXPECT(std::is_sorted(has_token.rbegin(), has_token.rend()));
  EXPECT(!has_token.empty() && has_token.front() && !has_token.back());
}

// Returns true if `function` opens a file in the directory.
bool OpensFilesIn(const std::string& directory,
                  const std::function<void()>& function) {
  const FileDescriptor watch(inotify_init1(IN_NONBLOCK));
  EXPECT(inotify_add_watch(watch.get(), directory.c_str(), IN_OPEN) >= 0);
  function();
  char events[4096];
  return read(watch.get(), events, sizeof(events)) > 0;
}

// Reading the counters takes a while, and some NICs have none.
TEST(CountersAreReadOnlyForTheLog) {
  Fixture fixture;
  fixture.store().Put("key", "data");
  FakeSystem system;
  system.AddGid("mlx5_0", 1, 3, "127.0.0.1", "ens0");
  system.SetCounter("mlx5_0", 1, "counters/port_rcv_data", "1");
  const std::string counters =
      system.root() + "/class/infiniband/mlx5_0/ports/1/counters";
  Options options =
      fixture.MakeOptions({kObject, fixture.directory().PathOf("copy")});
  options.sysfs = system.root();
  for (const int verbosity : {0, 1}) {
    options.verbosity = verbosity;
    EXPECT_EQ(OpensFilesIn(counters, [&options] { RunCp(options); }),
              verbosity > 0);
  }
}

}  // namespace
}  // namespace verbs3
