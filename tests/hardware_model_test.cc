// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the hardware tests do to a bucket, modeled with a fake store and a fake
// NIC. This shows that they delete only their own objects and that they can't
// pass without doing their work. It proves nothing about RDMA.
#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "cancel.h"
#include "exit_code.h"
#include "hardware/faults.h"
#include "hardware/hardware_tests.h"
#include "hardware/owned_objects.h"
#include "hardware/revoked.h"
#include "hardware/soak.h"
#include "memory_limits.h"
#include "nic.h"
#include "s3_config.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/testing.h"
#include "util.h"

namespace verbs3 {

namespace {

// The same on every machine, unless a test changes it. Global, because the
// function below has no other way to reach it.
MemoryLimits memory_limits = {.available = 8192 * kMib, .lockable = UINT64_MAX};

}  // namespace

// Replaces the function of the program.
MemoryLimits CurrentMemoryLimits() { return memory_limits; }

namespace {

constexpr char kParent[] = "tests/";

constexpr SoakSettings kSmallSoak = {.seconds = 0.5,
                                     .threads = 2,
                                     .requests_per_thread = 4,
                                     .largest_object = 64 * kKib};
constexpr FaultsSettings kSmallFaults = {.threads = 2,
                                         .requests_per_thread = 4,
                                         .objects = 40,
                                         .object_size = 64 * kKib};

// Returns objects that no test may touch. One that deletes everything below a
// prefix, and not only its own objects, would delete them.
std::map<std::string, std::string> ForeignObjects() {
  return {{"tests/soak/5", "sentinel"},
          {"tests/faults/5", "sentinel"},
          {"tests/revoked", "sentinel"},
          {"tests/other-run/0", "sentinel"}};
}

// What the hardware tests get instead of a cluster and NICs.
class Lab {
 public:
  Lab() : store_(&nic_), config_(store_.Config()) {
    AddNic("127.0.0.1");
    for (const auto& [key, data] : ForeignObjects()) {
      store_.Put(key, data);
    }
  }
  Lab(const Lab&) = delete;
  Lab& operator=(const Lab&) = delete;

  FakeNic& nic() { return nic_; }
  FakeStore& store() { return store_; }
  TestTarget Target() {
    return {.s3 = &config_,
            .nics = &nics_,
            .rdma = &nic_,
            .parent = {.bucket = "bucket", .key = kParent}};
  }
  // Makes the target have two NICs. Connections take turns with the paths, and
  // those of the second path go through `nic_of_second_path`.
  void UseTwoNics(size_t nic_of_second_path) {
    AddNic("127.0.0.2");
    config_ = store_.Config(/*path_count=*/2);
    config_.paths[1].nic = nic_of_second_path;
  }

  bool OnlyForeignObjectsLeft() const {
    return store_.objects() == ForeignObjects();
  }

 private:
  // There is no such device, so it has no counters.
  void AddNic(const std::string& ipv4) {
    Nic nic;
    nic.ibdev = "fake_" + std::to_string(nics_.size());
    nic.ipv4 = ipv4;
    nics_.push_back(nic);
  }

  FakeNic nic_;
  FakeStore store_;
  S3Config config_;
  std::vector<Nic> nics_;
};

// Returns a plan that gives an object other contents of the same size before
// every download, if its key ends with `name`. The store must outlive its last
// request.
FaultPlan WrongDataFor(const std::string& name, FakeStore* store) {
  return [name, store](const StoreRequest& request) {
    const auto objects = store->objects();
    const auto object = objects.find(request.key);
    if (request.method == "GET" && object != objects.end() &&
        request.key.ends_with(name)) {
      store->Put(request.key, std::string(object->second.size(), 'x'));
    }
    return Fault();
  };
}

bool IsWrite(const StoreRequest& request) {
  return request.method == "PUT" || request.method == "DELETE" ||
         request.method == "POST";
}

TEST(HardwareTestsPassAndDeleteOnlyTheirOwnObjects) {
  Lab lab;
  EXPECT(RunSoakTest(lab.Target(), kSmallSoak));
  EXPECT(lab.OnlyForeignObjectsLeft());
  EXPECT(RunFaultsTest(lab.Target(), kSmallFaults));
  EXPECT(lab.OnlyForeignObjectsLeft());
  EXPECT(RunRevokedTest(lab.Target()));
  EXPECT(lab.OnlyForeignObjectsLeft());
  EXPECT_EQ(lab.nic().live_registrations(), 0U);
}

TEST(TwoRunsAtOnceLeaveEachOtherAlone) {
  Lab lab;
  bool first_passed = false;
  bool second_passed = false;
  {
    const std::jthread first(
        [&] { first_passed = RunSoakTest(lab.Target(), kSmallSoak); });
    second_passed = RunSoakTest(lab.Target(), kSmallSoak);
  }
  EXPECT(first_passed);
  EXPECT(second_passed);
  EXPECT(lab.OnlyForeignObjectsLeft());
}

TEST(FailedRunDeletesWhatItWroteAndFails) {
  constexpr int kWorkingUploads = 10;
  std::atomic<int> uploads{0};
  Lab lab;
  lab.store().set_faults([&](const StoreRequest& request) {
    Fault fault;
    if (request.method == "PUT" && ++uploads > kWorkingUploads) {
      fault.apply = false;
      fault.reply = EmptyReply(403);
    }
    return fault;
  });
  EXPECT(!RunSoakTest(lab.Target(), kSmallSoak));
  EXPECT(uploads > kWorkingUploads);
  EXPECT(lab.OnlyForeignObjectsLeft());
}

TEST(ObjectsAreDeletedAfterEveryKindOfException) {
  Lab lab;
  const TestTarget target = lab.Target();
  OwnedObjects owned(target.s3, target.parent, "any");
  EXPECT(!RunAndDelete(owned, [&]() -> bool {
    lab.store().Put(owned.Claim("mine"), "data");
    throw std::bad_alloc();
  }));
  EXPECT(lab.OnlyForeignObjectsLeft());
}

TEST(CleanupThatTakesTooLongSaysWhatIsLeft) {
  Lab lab;
  const TestTarget target = lab.Target();
  OwnedObjects owned(target.s3, target.parent, "any");
  for (const char* name : {"first", "second"}) {
    lab.store().Put(owned.Claim(name), "data");
  }
  lab.store().set_faults([](const StoreRequest& /*request*/) {
    Fault fault;
    fault.apply = false;
    fault.reply = EmptyReply(503);
    return fault;
  });
  const double start = Now();
  bool is_clean = true;
  const std::string output =
      testing::OutputOf([&] { is_clean = owned.DeleteAll(/*seconds=*/0.2); });
  EXPECT(!is_clean);
  // Without the end, every object takes 2 seconds.
  EXPECT_LT(Now() - start, 1.5);
  EXPECT_CONTAINS(output, "NOT DELETED  s3://bucket/" + owned.prefix() + "f");
  EXPECT_CONTAINS(output, "NOT DELETED  s3://bucket/" + owned.prefix() + "s");
}

TEST(ObjectsOfUnansweredUploadsAreDeletedToo) {
  Lab lab;
  lab.store().set_faults([](const StoreRequest& request) {
    Fault fault;
    // The object is stored, but nobody says so.
    fault.answer = request.method != "PUT";
    return fault;
  });
  EXPECT(!RunSoakTest(lab.Target(), kSmallSoak));
  EXPECT(lab.store().Count("PUT") > 0);
  EXPECT(lab.OnlyForeignObjectsLeft());
}

TEST(OnlyClaimedKeysAreDeleted) {
  Lab lab;
  const TestTarget target = lab.Target();
  OwnedObjects owned(target.s3, target.parent, "soak");
  lab.store().Put(owned.Claim("mine"), "data");
  lab.store().Put(owned.prefix() + "not-claimed", "data");
  EXPECT(owned.DeleteAll(/*seconds=*/60));
  EXPECT_EQ(lab.store().Count("DELETE"), 1U);
  for (const StoreRequest& request : lab.store().log()) {
    EXPECT(!request.Has("list-type"));  // It never lists a prefix.
  }
  EXPECT(lab.store().objects().contains(owned.prefix() + "not-claimed"));
}

TEST(VersionedBucketIsRefusedBeforeTheFirstWrite) {
  Lab lab;
  for (const char* status : {"Enabled", "Suspended"}) {
    lab.store().set_versioning(status);
    EXPECT_ERROR(RunSoakTest(lab.Target(), kSmallSoak), status);
    EXPECT_ERROR(RunFaultsTest(lab.Target(), kSmallFaults), status);
    EXPECT_ERROR(RunRevokedTest(lab.Target()), status);
  }
  for (const StoreRequest& request : lab.store().log()) {
    EXPECT(!IsWrite(request));
  }
  EXPECT(lab.OnlyForeignObjectsLeft());
}

TEST(FailedCleanupFailsTheTest) {
  Lab lab;
  lab.store().set_faults([](const StoreRequest& request) {
    Fault fault;
    if (request.method == "DELETE") {
      fault.apply = false;
      fault.reply = EmptyReply(403);
    }
    return fault;
  });
  EXPECT(!RunRevokedTest(lab.Target()));
  EXPECT(!RunSoakTest(lab.Target(), kSmallSoak));
}

TEST(SoakWithoutVerifiedDownloadsFails) {
  Lab lab;
  SoakSettings settings = kSmallSoak;
  settings.seconds = 1.0e-9;
  EXPECT(!RunSoakTest(lab.Target(), settings));
  EXPECT_EQ(lab.store().Count("PUT"), 0U);
  EXPECT_EQ(lab.store().Count("DELETE"), 0U);
}

// The second path goes through the first NIC again.
TEST(SoakWithoutOneOfTheNicsFails) {
  Lab lab;
  lab.UseTwoNics(/*nic_of_second_path=*/0);
  bool has_passed = true;
  const std::string output = testing::OutputOf(
      [&] { has_passed = RunSoakTest(lab.Target(), kSmallSoak); });
  EXPECT(!has_passed);
  EXPECT_CONTAINS(output, "no payload moved through fake_1 (127.0.0.2)");
  EXPECT(lab.OnlyForeignObjectsLeft());
}

TEST(SoakUsesEveryNic) {
  Lab lab;
  lab.UseTwoNics(/*nic_of_second_path=*/1);
  EXPECT(RunSoakTest(lab.Target(), kSmallSoak));
  EXPECT(lab.OnlyForeignObjectsLeft());
}

TEST(FailedSetupChangesNothing) {
  Lab lab;
  lab.nic().set_registrations_until_failure(3);
  EXPECT_ERROR(RunSoakTest(lab.Target(), kSmallSoak), "injected");
  lab.nic().set_registrations_until_failure(3);
  EXPECT_ERROR(RunFaultsTest(lab.Target(), kSmallFaults), "injected");
  lab.nic().set_registrations_until_failure(0);
  EXPECT(!RunRevokedTest(lab.Target()));
  for (const StoreRequest& request : lab.store().log()) {
    EXPECT(!IsWrite(request));
  }
  EXPECT(lab.OnlyForeignObjectsLeft());
}

// ---- Negative controls: something is wrong, and the test has to say so ----

TEST(SoakTestNoticesWrongData) {
  Lab lab;
  lab.store().set_faults(WrongDataFor("", &lab.store()));
  bool has_passed = true;
  const std::string output = testing::OutputOf(
      [&] { has_passed = RunSoakTest(lab.Target(), kSmallSoak); });
  EXPECT(!has_passed);
  EXPECT_CONTAINS(output, "WRONG DATA");
  EXPECT(lab.OnlyForeignObjectsLeft());
}

TEST(FaultsTestNoticesWrongData) {
  Lab lab;
  lab.store().set_faults(WrongDataFor("/7", &lab.store()));
  bool has_passed = true;
  const std::string output = testing::OutputOf(
      [&] { has_passed = RunFaultsTest(lab.Target(), kSmallFaults); });
  EXPECT(!has_passed);
  EXPECT_CONTAINS(output, "FAIL  1 of 40 objects are wrong");
  EXPECT(lab.OnlyForeignObjectsLeft());
}

TEST(RevokedTestNoticesWrongData) {
  Lab lab;
  lab.store().set_faults([](const StoreRequest& /*request*/) {
    Fault fault;
    fault.rdma_bytes = 4096;
    return fault;
  });
  bool has_passed = true;
  const std::string output =
      testing::OutputOf([&] { has_passed = RunRevokedTest(lab.Target()); });
  EXPECT(!has_passed);
  EXPECT_CONTAINS(output, "FAIL  the next download works WRONG DATA");
  EXPECT_CONTAINS(output, "ok    the old buffer is untouched");
}

// Old tokens go on working through this NIC.
TEST(RevokedTestNoticesWhatChangesAnOldBuffer) {
  for (const size_t unprotected_nic : {0U, 1U}) {
    Lab lab;
    lab.UseTwoNics(/*nic_of_second_path=*/1);
    lab.nic().set_unprotected_nic(unprotected_nic);
    bool has_passed = true;
    const std::string output =
        testing::OutputOf([&] { has_passed = RunRevokedTest(lab.Target()); });
    EXPECT(!has_passed);
    const size_t failure = output.find("FAIL  the old buffer is untouched");
    const size_t second_nic = output.find("NIC fake_1");
    EXPECT(failure != std::string::npos && second_nic != std::string::npos);
    EXPECT_EQ(failure > second_nic, unprotected_nic == 1);
    EXPECT_CONTAINS(output, " bytes changed");
    EXPECT(lab.OnlyForeignObjectsLeft());
  }
}

// Bad tokens work through this NIC, so nothing can be noticed.
TEST(FaultsTestFailsIfAFaultGoesUnnoticed) {
  Lab lab;
  lab.nic().set_unprotected_nic(0);
  EXPECT(!RunFaultsTest(lab.Target(), kSmallFaults));
  EXPECT(lab.OnlyForeignObjectsLeft());
}

// Faults on one NIC say nothing about the other.
TEST(FaultsAreExpectedOnEveryNic) {
  {
    Lab lab;
    lab.UseTwoNics(/*nic_of_second_path=*/1);
    EXPECT(RunFaultsTest(lab.Target(), kSmallFaults));
    EXPECT(lab.OnlyForeignObjectsLeft());
  }
  for (const size_t unprotected_nic : {0U, 1U}) {
    Lab lab;
    lab.UseTwoNics(/*nic_of_second_path=*/1);
    lab.nic().set_unprotected_nic(unprotected_nic);
    EXPECT(!RunFaultsTest(lab.Target(), kSmallFaults));
    EXPECT(lab.OnlyForeignObjectsLeft());
  }
  // Both have to be used at all.
  Lab lab;
  lab.UseTwoNics(/*nic_of_second_path=*/0);
  EXPECT(!RunFaultsTest(lab.Target(), kSmallFaults));
}

// It registers every buffer more than once. So it needs more than the 16 MiB of
// its 8 buffers.
TEST(FaultsTestPlansAllItsRegistrations) {
  constexpr uint64_t kTooLittle = 16 * kMib + kMib / 2;
  memory_limits.lockable = kTooLittle;
  Lab lab;
  lab.nic().set_lock_limit(kTooLittle);
  EXPECT_ERROR(RunFaultsTest(lab.Target(), kSmallFaults), "ulimit -l");
  constexpr uint64_t kEnough = 64 * kMib;
  memory_limits.lockable = kEnough;
  lab.nic().set_lock_limit(kEnough);
  EXPECT(RunFaultsTest(lab.Target(), kSmallFaults));
}

// A request that is refused for another reason would fail with any token.
TEST(RevokedTokensHaveToBeTried) {
  for (const char* method : {"PUT", "GET"}) {
    for (const int status : {403, 404, 503}) {
      std::atomic<int> downloads{0};
      Lab lab;
      lab.store().set_faults([&](const StoreRequest& request) {
        Fault fault;
        // The downloads take turns: one with the old token, one with the new.
        const bool has_old_token =
            request.key.ends_with("failed-upload") ||
            (request.method == "GET" && !request.key.empty() &&
             ++downloads % 2 == 1);
        if (has_old_token && request.method == method) {
          fault.apply = false;
          fault.reply = EmptyReply(status);
        }
        return fault;
      });
      EXPECT(!RunRevokedTest(lab.Target()));
      EXPECT(lab.OnlyForeignObjectsLeft());
    }
  }
}

// Some servers do that after a failed transfer, and don't announce it. It says
// nothing about the NIC.
TEST(ConnectionsMayCloseAfterEveryTransfer) {
  Lab lab;
  lab.store().set_faults([](const StoreRequest& request) {
    Fault fault;
    fault.closes_connection = request.headers.contains("x-amz-rdma-token");
    return fault;
  });
  EXPECT(RunRevokedTest(lab.Target()));
  EXPECT(lab.OnlyForeignObjectsLeft());
}

TEST(RevokedTestUsesEveryNicOnce) {
  Lab lab;
  lab.UseTwoNics(/*nic_of_second_path=*/1);
  bool has_passed = false;
  const std::string output =
      testing::OutputOf([&] { has_passed = RunRevokedTest(lab.Target()); });
  EXPECT(has_passed);
  EXPECT_CONTAINS(output, "NIC fake_0, 127.0.0.1\n");
  EXPECT_CONTAINS(output, "NIC fake_1, 127.0.0.2\n");
}

TEST(InterruptedTestsDeleteTheirObjects) {
  std::atomic<int> uploads{0};
  Lab lab;
  lab.store().set_faults([&](const StoreRequest& request) {
    if (request.method == "PUT" && ++uploads == 3) {
      interrupted = true;
    }
    return Fault{};
  });
  SoakSettings long_soak = kSmallSoak;
  long_soak.seconds = 60;
  FaultsSettings many_faults = kSmallFaults;
  many_faults.objects = 100000;
  many_faults.object_size = 8192;
  const std::function<bool()> tests[] = {
      [&] { return RunSoakTest(lab.Target(), long_soak); },
      [&] { return RunFaultsTest(lab.Target(), many_faults); },
      [&] { return RunRevokedTest(lab.Target()); }};
  for (const auto& test : tests) {
    uploads = 0;
    int exit_code = -1;
    const std::string output = testing::OutputOf(
        [&] { exit_code = HardwareTestMain("the test", test); });
    EXPECT_EQ(exit_code, kInterruptedExitCode);
    EXPECT_CONTAINS(output, "below s3://bucket/tests/");
    EXPECT_CONTAINS(output, "FAILED\n");
    // There are some more until everybody has noticed it, but far from all.
    EXPECT(uploads >= 3 && uploads < 10000);
    EXPECT(lab.OnlyForeignObjectsLeft());
    interrupted = false;
  }
}

TEST(CtrlCReachesEveryHardwareTest) {
  const int exit_code = HardwareTestMain("the test", [] {
    raise(SIGINT);
    return !interrupted;
  });
  EXPECT_EQ(exit_code, kInterruptedExitCode);
}

// Asking for the versioning needs a permission of its own.
TEST(OldVersionsAreNoticedWithoutAsking) {
  Lab lab;
  lab.store().set_versioning("Enabled");
  lab.store().set_faults([](const StoreRequest& request) {
    Fault fault;
    if (request.Has("versioning")) {
      fault.reply = EmptyReply(403);
    }
    return fault;
  });
  bool passed = true;
  const std::string output =
      testing::OutputOf([&] { passed = RunRevokedTest(lab.Target()); });
  EXPECT(!passed);
  EXPECT_CONTAINS(output, "NOT DELETED");
  EXPECT_CONTAINS(output, "keeps old versions");
  EXPECT(!RunSoakTest(lab.Target(), kSmallSoak));
}

TEST(BadArgumentsAreRefused) {
  for (const char* text : {"", "0", "-1", "abc", "1x", "nan", "inf", "1e999"}) {
    EXPECT_ERROR(ParseSeconds(text), "seconds");
  }
  EXPECT_EQ(ParseSeconds("1.5"), 1.5);
  for (const char* url : {"", "bucket/prefix", "s3://", "s3:///prefix"}) {
    EXPECT_ERROR(ParseTestPrefix(url), "not an S3 URL");
  }
  EXPECT_ERROR(ParseTestPrefix("s3://bucket"), "whole bucket");
  EXPECT_EQ(ParseTestPrefix("s3://bucket/a").key, "a/");
}

}  // namespace
}  // namespace verbs3
