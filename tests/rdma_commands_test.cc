// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The real commands over RDMA, from the options to the result, with a fake
// store and two fake NICs. Nothing here says how real NICs behave.
#include <sys/inotify.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "commands.h"
#include "memory_limits.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/fake_system.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

namespace fs = std::filesystem;

constexpr size_t kPart = 5 << 20;
constexpr size_t kSize = 2 * kPart + 1000;

FakeNic* fake_nic = nullptr;

// The commands want an object of their own.
class SharedNic : public Rdma {
 public:
  std::unique_ptr<RdmaBuffer> RegisterBuffer(void* buf,
                                             uint64_t size) override {
    return fake_nic->RegisterBuffer(buf, size);
  }
  int Mtu(size_t nic) const override { return fake_nic->Mtu(nic); }
  std::string Describe() const override { return fake_nic->Describe(); }
};

}  // namespace

// These two replace the functions of the program, see CMakeLists.txt.
std::unique_ptr<Rdma> OpenRdma(const std::vector<Nic>&, const RdmaSettings&) {
  return std::make_unique<SharedNic>();
}
void RequireRdmaLibraries() {}

// The same on every machine
static MemoryLimits memory_limits;
MemoryLimits CurrentMemoryLimits() { return memory_limits; }

namespace {

std::string ReadFile(const fs::path& path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), {}};
}

// No two blocks of it are the same, so that mixed up parts can't go unnoticed.
std::string Data(size_t size, unsigned seed) {
  std::string data(size, '\0');
  for (size_t i = 0; i < size; ++i) {
    seed = seed * 1103515245 + 12345;
    data[i] = static_cast<char>(seed >> 16);
  }
  return data;
}

class Fixture {
 public:
  explicit Fixture(bool store_has_rdma = true)
      : store_(store_has_rdma ? &nic : nullptr) {
    fake_nic = &nic;
    memory_limits = {uint64_t{8} << 30, UINT64_MAX};
    system_.AddGid("mlx5_0", 1, 3, "127.0.0.1", "ens0");
    system_.AddGid("mlx5_1", 1, 3, "127.0.0.2", "ens1");
    char name[] = "/tmp/verbs3-test-XXXXXX";
    directory_ = mkdtemp(name);
    setenv("AWS_ACCESS_KEY_ID", "fake", 1);
    setenv("AWS_SECRET_ACCESS_KEY", "fake", 1);
    setenv("HOME", name, 1);
  }
  ~Fixture() { fs::remove_all(directory_); }

  Options Arguments(const std::vector<std::string>& arguments) const {
    Options options;
    options.args = arguments;
    options.endpoint = "http://127.0.0.1:" + std::to_string(store_.port());
    options.threads = 2;
    options.concurrency = 2;
    options.part_size = kPart;
    options.sysfs = system_.root();
    return options;
  }
  fs::path directory() const { return directory_; }
  const FakeSystem& system() const { return system_; }
  FakeStore& store() { return store_; }

  FakeNic nic;

 private:
  FakeStore store_;
  FakeSystem system_;
  fs::path directory_;
};

bool HasToken(const StoreRequest& request) {
  return request.headers.count("x-amz-rdma-token") > 0;
}

// Does this request move the data of an object?
bool MovesData(const StoreRequest& request) {
  return request.method == "PUT" ||
         (request.method == "GET" && !request.key.empty() &&
          !request.Has("uploadId"));
}

std::string GidInToken(const std::string& address) {
  std::string text;
  for (const uint8_t byte : GidOf(address)) {
    text += StrFormat("%02x", byte);
  }
  return text;
}

// Every request for data names a buffer, of the NIC that its connection uses,
// and has no data in its body. Returns how many went through each NIC.
std::map<std::string, int> ExpectOnlyRdma(const FakeStore& store) {
  std::map<std::string, int> requests;
  for (const StoreRequest& request : store.log()) {
    EXPECT_EQ(HasToken(request), MovesData(request));
    TokenInfo token;
    if (!HasToken(request) ||
        !DecodeToken(request.headers.at("x-amz-rdma-token"), token)) {
      continue;
    }
    EXPECT_EQ(token.gid, GidInToken(request.client));
    if (request.method == "PUT") {
      EXPECT_EQ(request.headers.at("content-length"), "0");
    }
    ++requests[request.client];
  }
  return requests;
}

// ---- cp and sync ----

TEST(CopiesMoveAllDataByRdma) {
  for (const char* nics : {"", "mlx5_0,mlx5_1"}) {
    for (const size_t size : {size_t{1000}, kPart, kSize}) {
      Fixture f;
      const std::string data = Data(size, 1);
      const fs::path file = f.directory() / "file";
      const fs::path copy = f.directory() / "copy";
      std::ofstream(file, std::ios::binary) << data;

      Options upload = f.Arguments({file, "s3://bucket/key"});
      upload.nics = nics;
      std::string output = testing::OutputOf([&] { RunCp(upload); });
      EXPECT(output.find(" over RDMA\n") != std::string::npos);
      EXPECT(f.store().objects().at("key") == data);

      Options download = f.Arguments({"s3://bucket/key", copy});
      download.nics = nics;
      output = testing::OutputOf([&] { RunCp(download); });
      EXPECT(output.find(" over RDMA\n") != std::string::npos);
      EXPECT(ReadFile(copy) == data);

      const size_t parts = size > kPart ? 3 : 1;
      const std::map<std::string, int> requests = ExpectOnlyRdma(f.store());
      size_t count = 0;
      for (const auto& [address, of_nic] : requests) {
        count += static_cast<size_t>(of_nic);
      }
      EXPECT_EQ(count, 2 * parts);
      EXPECT_EQ(requests.size(), *nics && parts > 1 ? 2u : 1u);
      EXPECT_EQ(f.nic.live_registrations(), 0u);
    }
  }
}

TEST(SyncMovesAllDataByRdma) {
  Fixture f;
  const fs::path tree = f.directory() / "tree";
  fs::create_directories(tree / "below");
  std::map<std::string, std::string> expected;
  for (const auto& [name, size] :
       {std::pair("small", size_t{10}), std::pair("below/large", kSize),
        std::pair("below/other", kPart)}) {
    expected["x/" + std::string(name)] =
        Data(size, static_cast<unsigned>(size));
    std::ofstream(tree / name, std::ios::binary)
        << expected["x/" + std::string(name)];
  }
  RunSync(f.Arguments({tree, "s3://bucket/x/"}));
  EXPECT(f.store().objects() == expected);
  ExpectOnlyRdma(f.store());
}

// W02: the empty body is the object then, not a sign that RDMA is missing.
TEST(EmptyFilesNeedNoRdma) {
  Fixture f;
  const fs::path file = f.directory() / "file";
  const fs::path copy = f.directory() / "copy";
  std::ofstream(file, std::ios::binary);
  RunCp(f.Arguments({file, "s3://bucket/key"}));
  EXPECT(f.store().objects().at("key").empty());
  RunCp(f.Arguments({"s3://bucket/key", copy}));
  EXPECT(fs::exists(copy) && fs::is_empty(copy));
  for (const StoreRequest& request : f.store().log()) {
    EXPECT(!HasToken(request));
  }
}

// Fails the first attempt of the request that moves the second part.
class SecondPartFails {
 public:
  explicit SecondPartFails(const Fault& fault) : fault_(fault) {}
  Fault operator()(const StoreRequest& request) {
    const auto range = request.headers.find("range");
    const bool second =
        (request.Has("partNumber") && request.query.at("partNumber") == "2") ||
        (range != request.headers.end() &&
         range->second.starts_with("bytes=" + std::to_string(kPart)));
    if (!second || !MovesData(request)) {
      return {};
    }
    const std::lock_guard lock(seen_->mutex);
    seen_->tokens.push_back(request.headers.at("x-amz-rdma-token"));
    return seen_->tokens.size() == 1 ? fault_ : Fault{};
  }
  std::vector<std::string> tokens() const {
    const std::lock_guard lock(seen_->mutex);
    return seen_->tokens;
  }

 private:
  struct Seen {
    std::mutex mutex;
    std::vector<std::string> tokens;
  };
  const Fault fault_;
  std::shared_ptr<Seen> seen_ = std::make_shared<Seen>();  // of all copies
};

// W07.04, W08.02: with a new buffer each time
TEST(LostPartsAreMovedAgain) {
  const std::string data = Data(kSize, 1);
  Fault no_answer;
  no_answer.answer = false;
  Fault data_missing;
  data_missing.rdma_bytes = kPart - 4096;  // the last packet got lost
  struct Case {
    bool upload;
    Fault fault;
  };
  for (const Case& c :
       {Case{true, no_answer}, {false, no_answer}, {false, data_missing}}) {
    Fixture f;
    const fs::path file = f.directory() / "file";
    if (c.upload) {
      std::ofstream(file, std::ios::binary) << data;
    } else {
      f.store().Put("key", data);
    }
    const SecondPartFails plan(c.fault);
    f.store().set_faults(plan);
    const Options options = c.upload ? f.Arguments({file, "s3://bucket/key"})
                                     : f.Arguments({"s3://bucket/key", file});
    const std::string output = testing::OutputOf([&] { RunCp(options); });
    EXPECT(output.find("1 request had to be retried") != std::string::npos);
    EXPECT(f.store().objects().at("key") == data);
    EXPECT(ReadFile(file) == data);
    // Old versions of libcurl can send the lost request again, with the old
    // token. Its answer doesn't count, see S3Conn::OnSend().
    const std::vector<std::string> tokens = plan.tokens();
    EXPECT_EQ(std::set(tokens.begin(), tokens.end()).size(), 2u);
    EXPECT(tokens.front() != tokens.back());
    ExpectOnlyRdma(f.store());
  }
}

// W07.04: no command goes on over HTTP by itself.
TEST(ServerWithoutRdmaIsRefused) {
  for (const size_t size : {size_t{1000}, kSize}) {
    Fixture f(/*store_has_rdma=*/false);
    const fs::path file = f.directory() / "file";
    const fs::path copy = f.directory() / "copy";
    std::ofstream(file, std::ios::binary) << Data(size, 1);
    EXPECT_ERROR(RunCp(f.Arguments({file, "s3://bucket/key"})),
                 "it ignored the RDMA token");
    EXPECT_EQ(f.store().open_uploads(), 0u);

    f.store().Put("key", Data(size, 1));
    EXPECT_ERROR(RunCp(f.Arguments({"s3://bucket/key", copy})),
                 "it ignored the RDMA token");
    EXPECT(!fs::exists(copy));
    EXPECT(f.store().Count("PUT") > 0 && f.store().Count("GET") > 0);
    ExpectOnlyRdma(f.store());
  }
}

// ---- check ----

TEST(CheckSaysWhatItFound) {
  Fault refused;
  refused.apply = false;
  refused.reply = StoreReply{403, {}, "", {}};
  Fault data_missing;
  data_missing.rdma_bytes = 0;
  struct Case {
    const char* method;  // that fails
    Fault fault;
    int exit_code;
    const char* verdict;
  };
  for (const Case& c :
       {Case{"none", {}, 0, "RDMA works in both directions on all 2 paths."},
        Case{"GET", data_missing, 1, "RDMA is NOT working."},
        Case{"DELETE", refused, 1, "2 test objects could not be deleted"}}) {
    Fixture f;
    f.store().set_faults([&](const StoreRequest& request) {
      const bool fails = request.method == c.method &&
                         (HasToken(request) || request.method == "DELETE");
      return fails ? c.fault : Fault{};
    });
    Options options = f.Arguments({"s3://bucket/x/"});
    options.nics = "mlx5_0,mlx5_1";
    int exit_code = -1;
    const std::string output =
        testing::OutputOf([&] { exit_code = RunCheck(options); });
    EXPECT_EQ(exit_code, c.exit_code);
    EXPECT(output.find(c.verdict) != std::string::npos);
    EXPECT_EQ(f.store().objects().size(), c.fault.reply ? 2u : 0u);
  }
}

// ---- bench ----

Fault Slowly(const StoreRequest&) {
  Fault fault;
  fault.delay = std::chrono::milliseconds(2);
  return fault;
}

// W14.03: the plan has to suit both transports, and the memory that is there.
TEST(ComparisonFitsIntoTheLockedMemory) {
  constexpr uint64_t kLimit = 16 << 20;
  Fixture f;
  memory_limits.lockable = kLimit;
  f.nic.lock_limit = kLimit;
  f.store().set_faults(Slowly);
  Options options = f.Arguments({"s3://bucket/x/"});
  options.compare = true;
  options.part_size = 4096;
  options.warmup = 0.1;
  options.duration = 0.2;

  options.threads = 4;
  options.concurrency = 4;
  EXPECT_ERROR(RunBench(options), "for queues, but `ulimit -l` allows");
  EXPECT_EQ(f.store().Count("PUT"), 0u);

  options.threads = 0;
  options.concurrency = 0;
  int exit_code = -1;
  const std::string output =
      testing::OutputOf([&] { exit_code = RunBench(options); });
  EXPECT_EQ(exit_code, 0);
  EXPECT(output.find("because `ulimit -l` allows only 16.0 MiB") !=
         std::string::npos);
  EXPECT(output.find("RDMA PUT    RDMA GET     TCP PUT     TCP GET") !=
         std::string::npos);
  EXPECT(f.store().objects().empty());

  // First everything has a token, then nothing.
  std::vector<bool> tokens;
  for (const StoreRequest& request : f.store().log()) {
    if (MovesData(request)) {
      tokens.push_back(HasToken(request));
    }
  }
  EXPECT(std::is_sorted(tokens.rbegin(), tokens.rend()));
  EXPECT(!tokens.empty() && tokens.front() && !tokens.back());
}

// W16.03: reading the counters takes a while, and some NICs have none.
TEST(CountersAreReadOnlyForTheLog) {
  Fixture f;
  f.store().Put("key", "data");
  FakeSystem system;
  system.AddGid("mlx5_0", 1, 3, "127.0.0.1", "ens0");
  system.SetCounter("mlx5_0", 1, "counters/port_rcv_data", "1");
  const std::string counters =
      system.root() + "/class/infiniband/mlx5_0/ports/1/counters";
  Options options = f.Arguments({"s3://bucket/key", f.directory() / "copy"});
  options.sysfs = system.root();
  for (const int verbose : {0, 1}) {
    const int watch = inotify_init1(IN_NONBLOCK);
    EXPECT(inotify_add_watch(watch, counters.c_str(), IN_OPEN) >= 0);
    options.verbose = verbose;
    RunCp(options);
    char events[4096];
    EXPECT_EQ(read(watch, events, sizeof(events)) > 0, verbose > 0);
    close(watch);
  }
}

}  // namespace
}  // namespace verbs3
