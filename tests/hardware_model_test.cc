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
#include <string>
#include <thread>
#include <vector>

#include "cancel.h"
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

namespace verbs3 {

// Replaces the function of the program with one that says the same on every
// machine.
MemoryLimits CurrentMemoryLimits() { return {uint64_t{8} << 30, UINT64_MAX}; }

namespace {

constexpr char kParent[] = "tests/";

constexpr SoakSettings kSmallSoak = {.seconds = 0.5,
                                     .threads = 2,
                                     .requests_per_thread = 4,
                                     .largest_object = 64 << 10};
constexpr FaultsSettings kSmallFaults = {.threads = 2,
                                         .requests_per_thread = 4,
                                         .objects = 40,
                                         .object_size = 64 << 10};

// Returns objects that no test may touch. Early versions of the tests would
// have deleted them.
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
    for (const auto& [key, data] : ForeignObjects()) {
      store_.Put(key, data);
    }
  }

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
    nics_.resize(2);
    config_ = store_.Config(/*path_count=*/2);
    config_.paths[1].nic = nic_of_second_path;
  }

  bool OnlyForeignObjectsLeft() const {
    return store_.objects() == ForeignObjects();
  }

 private:
  FakeNic nic_;
  FakeStore store_;
  S3Config config_;
  // At first there is none, so that no port counters are read.
  std::vector<Nic> nics_;
};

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
  std::thread first(
      [&] { first_passed = RunSoakTest(lab.Target(), kSmallSoak); });
  const bool second_passed = RunSoakTest(lab.Target(), kSmallSoak);
  first.join();
  EXPECT(first_passed);
  EXPECT(second_passed);
  EXPECT(lab.OnlyForeignObjectsLeft());
}

TEST(FailedRunDeletesWhatItWroteAndFails) {
  std::atomic<int> uploads{0};
  Lab lab;
  lab.store().set_faults([&](const StoreRequest& request) {
    Fault fault;
    if (request.method == "PUT" && ++uploads > 10) {
      fault.apply = false;
      fault.reply = EmptyReply(403);
    }
    return fault;
  });
  EXPECT(!RunSoakTest(lab.Target(), kSmallSoak));
  EXPECT(uploads > 10);
  EXPECT(lab.OnlyForeignObjectsLeft());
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
  EXPECT(owned.DeleteAll());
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

// The negative control: bad tokens work here, so nothing can be noticed.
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
    fault.last = request.headers.contains("x-amz-rdma-token");
    return fault;
  });
  EXPECT(RunRevokedTest(lab.Target()));
  EXPECT(lab.OnlyForeignObjectsLeft());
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
    EXPECT_EQ(exit_code, 130);
    EXPECT(output.find("below s3://bucket/tests/") != std::string::npos);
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
  EXPECT_EQ(exit_code, 130);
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
  EXPECT(output.find("NOT DELETED") != std::string::npos);
  EXPECT(output.find("keeps old versions") != std::string::npos);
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
