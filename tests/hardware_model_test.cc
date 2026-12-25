// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the hardware tests do to a bucket, modeled with a fake store and a fake
// NIC. This shows that they delete only their own objects and that they can't
// pass without doing their work. It proves nothing about RDMA.  W01.01-W01.03
#include <atomic>
#include <csignal>
#include <functional>
#include <thread>

#include "cancel.h"
#include "hardware/hardware_tests.h"
#include "hardware/owned_objects.h"
#include "memory_limits.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/testing.h"

namespace verbs3 {

// The same on every machine
MemoryLimits CurrentMemoryLimits() { return {uint64_t{8} << 30, UINT64_MAX}; }

namespace {

const std::string kParent = "tests/";
// Names that earlier versions of the tests would have deleted
const std::map<std::string, std::string> kForeign = {
    {"tests/soak/5", "sentinel"},
    {"tests/faults/5", "sentinel"},
    {"tests/revoked", "sentinel"},
    {"tests/other-run/0", "sentinel"}};

SoakSettings SmallSoak() { return {0.5, 2, 4, 64 << 10}; }
FaultsSettings SmallFaults() { return {2, 4, 40, 64 << 10}; }

struct Lab {
  FakeNic nic;
  FakeStore store{&nic};
  S3Config config = store.Config();
  std::vector<Nic> nics;  // none, so that no port counters are read

  Lab() {
    for (const auto& [key, data] : kForeign) {
      store.Put(key, data);
    }
  }
  TestTarget target() { return {config, nics, nic, {"bucket", kParent}}; }
  bool OnlyForeignLeft() const { return store.objects() == kForeign; }
};

bool IsWrite(const StoreRequest& request) {
  return request.method == "PUT" || request.method == "DELETE" ||
         request.method == "POST";
}

TEST(HardwareTestsPassAndDeleteOnlyTheirOwnObjects) {
  Lab lab;
  EXPECT(RunSoakTest(lab.target(), SmallSoak()));
  EXPECT(lab.OnlyForeignLeft());
  EXPECT(RunFaultsTest(lab.target(), SmallFaults()));
  EXPECT(lab.OnlyForeignLeft());
  EXPECT(RunRevokedTest(lab.target()));
  EXPECT(lab.OnlyForeignLeft());
  EXPECT_EQ(lab.nic.live_registrations(), 0u);
}

TEST(TwoRunsAtOnceLeaveEachOtherAlone) {
  Lab lab;
  bool first = false;
  bool second = false;
  std::thread other([&] { first = RunSoakTest(lab.target(), SmallSoak()); });
  second = RunSoakTest(lab.target(), SmallSoak());
  other.join();
  EXPECT(first);
  EXPECT(second);
  EXPECT(lab.OnlyForeignLeft());
}

TEST(FailedRunDeletesWhatItWroteAndFails) {
  std::atomic<int> uploads{0};
  Lab lab;
  lab.store.set_faults([&](const StoreRequest& request) {
    Fault fault;
    if (request.method == "PUT" && ++uploads > 10) {
      fault.apply = false;
      fault.reply = StoreReply{403, {}, "", {}};
    }
    return fault;
  });
  EXPECT(!RunSoakTest(lab.target(), SmallSoak()));
  EXPECT(uploads > 10);
  EXPECT(lab.OnlyForeignLeft());
}

TEST(ObjectsOfUnansweredUploadsAreDeletedToo) {
  Lab lab;
  lab.store.set_faults([](const StoreRequest& request) {
    Fault fault;
    fault.answer = request.method != "PUT";  // stored, but nobody says so
    return fault;
  });
  EXPECT(!RunSoakTest(lab.target(), SmallSoak()));
  EXPECT(lab.store.Count("PUT") > 0);
  EXPECT(lab.OnlyForeignLeft());
}

TEST(OnlyClaimedKeysAreDeleted) {
  Lab lab;
  OwnedObjects owned(lab.config, {"bucket", kParent}, "soak");
  lab.store.Put(owned.Claim("mine"), "data");
  lab.store.Put(owned.prefix() + "not-claimed", "data");
  EXPECT(owned.DeleteAll());
  EXPECT_EQ(lab.store.Count("DELETE"), 1u);
  for (const StoreRequest& request : lab.store.log()) {
    EXPECT(!request.Has("list-type"));  // it never lists a prefix
  }
  EXPECT(lab.store.objects().count(owned.prefix() + "not-claimed") == 1);
}

TEST(VersionedBucketIsRefusedBeforeTheFirstWrite) {
  Lab lab;
  for (const char* status : {"Enabled", "Suspended"}) {
    lab.store.set_versioning(status);
    EXPECT_ERROR(RunSoakTest(lab.target(), SmallSoak()), status);
    EXPECT_ERROR(RunFaultsTest(lab.target(), SmallFaults()), status);
    EXPECT_ERROR(RunRevokedTest(lab.target()), status);
  }
  for (const StoreRequest& request : lab.store.log()) {
    EXPECT(!IsWrite(request));
  }
  EXPECT(lab.OnlyForeignLeft());
}

TEST(FailedCleanupFailsTheTest) {
  Lab lab;
  lab.store.set_faults([](const StoreRequest& request) {
    Fault fault;
    if (request.method == "DELETE") {
      fault.apply = false;
      fault.reply = StoreReply{403, {}, "", {}};
    }
    return fault;
  });
  EXPECT(!RunRevokedTest(lab.target()));
  EXPECT(!RunSoakTest(lab.target(), SmallSoak()));
}

TEST(SoakWithoutVerifiedDownloadsFails) {
  Lab lab;
  SoakSettings settings = SmallSoak();
  settings.seconds = 1e-9;
  EXPECT(!RunSoakTest(lab.target(), settings));
  EXPECT_EQ(lab.store.Count("PUT"), 0u);
  EXPECT_EQ(lab.store.Count("DELETE"), 0u);
}

TEST(FailedSetupChangesNothing) {
  Lab lab;
  lab.nic.registrations_until_failure = 3;
  EXPECT_ERROR(RunSoakTest(lab.target(), SmallSoak()), "injected");
  lab.nic.registrations_until_failure = 3;
  EXPECT_ERROR(RunFaultsTest(lab.target(), SmallFaults()), "injected");
  lab.nic.registrations_until_failure = 0;
  EXPECT(!RunRevokedTest(lab.target()));
  size_t writes = 0;
  for (const StoreRequest& request : lab.store.log()) {
    writes += IsWrite(request);
  }
  EXPECT_EQ(writes, 0u);
  EXPECT(lab.OnlyForeignLeft());
}

TEST(FaultsTestFailsIfAFaultGoesUnnoticed) {
  // The negative control: bad tokens work here, so nothing can be noticed.
  Lab lab;
  lab.nic.unprotected_nic = 0;
  EXPECT(!RunFaultsTest(lab.target(), SmallFaults()));
  EXPECT(lab.OnlyForeignLeft());
}

// W07.04: faults on one NIC say nothing about the other.
TEST(FaultsAreExpectedOnEveryNic) {
  for (const int unprotected : {-1, 0, 1}) {
    Lab lab;
    lab.nics.resize(2);
    lab.config = lab.store.Config(2);
    lab.config.paths[1].nic = 1;
    lab.nic.unprotected_nic = unprotected;
    EXPECT_EQ(RunFaultsTest(lab.target(), SmallFaults()), unprotected == -1);
    EXPECT(lab.OnlyForeignLeft());
  }
  // Both have to be used at all.
  Lab lab;
  lab.nics.resize(2);
  lab.config = lab.store.Config(2);
  EXPECT(!RunFaultsTest(lab.target(), SmallFaults()));
}

// An upload that is refused for another reason would fail with any token.
TEST(RevokedTokensHaveToBeTried) {
  for (const char* method : {"PUT", "GET"}) {
    for (const int status : {403, 404, 503}) {
      Lab lab;
      int downloads = 0;
      lab.store.set_faults([&](const StoreRequest& request) {
        Fault fault;
        // The downloads take turns: one with the old token, one with the new.
        const bool stale = request.key.ends_with("failed-upload") ||
                           (request.method == "GET" && !request.key.empty() &&
                            ++downloads % 2 == 1);
        if (stale && request.method == method) {
          fault.apply = false;
          fault.reply = StoreReply{status, {}, "", {}};
        }
        return fault;
      });
      EXPECT(!RunRevokedTest(lab.target()));
      EXPECT(lab.OnlyForeignLeft());
    }
  }
}

// Some servers do that after a failed transfer, and don't announce it. It says
// nothing about the NIC.
TEST(ConnectionsMayCloseAfterEveryTransfer) {
  Lab lab;
  lab.store.set_faults([](const StoreRequest& request) {
    Fault fault;
    fault.last = request.headers.count("x-amz-rdma-token") > 0;
    return fault;
  });
  EXPECT(RunRevokedTest(lab.target()));
  EXPECT(lab.OnlyForeignLeft());
}

TEST(InterruptedTestsDeleteTheirObjects) {
  std::atomic<int> uploads{0};
  Lab lab;
  lab.store.set_faults([&](const StoreRequest& request) {
    if (request.method == "PUT" && ++uploads == 3) {
      interrupted = true;
    }
    return Fault{};
  });
  const std::function<bool()> tests[] = {
      [&] { return RunSoakTest(lab.target(), {60, 2, 4, 64 << 10}); },
      [&] { return RunFaultsTest(lab.target(), {2, 4, 100000, 8192}); },
      [&] { return RunRevokedTest(lab.target()); }};
  for (const auto& test : tests) {
    uploads = 0;
    int exit_code = -1;
    const std::string output = testing::OutputOf(
        [&] { exit_code = HardwareTestMain("the test", test); });
    EXPECT_EQ(exit_code, 130);
    EXPECT(output.find("below s3://bucket/tests/") != std::string::npos);
    // Some more until everybody has noticed it, but far from all
    EXPECT(uploads >= 3 && uploads < 10000);
    EXPECT(lab.OnlyForeignLeft());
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

// W13.02: asking for the versioning needs a permission of its own.
TEST(OldVersionsAreNoticedWithoutAsking) {
  Lab lab;
  lab.store.set_versioning("Enabled");
  lab.store.set_faults([](const StoreRequest& request) {
    Fault fault;
    if (request.Has("versioning")) {
      fault.reply = StoreReply{403, {}, "", {}};
    }
    return fault;
  });
  bool passed = true;
  const std::string output =
      testing::OutputOf([&] { passed = RunRevokedTest(lab.target()); });
  EXPECT(!passed);
  EXPECT(output.find("NOT DELETED") != std::string::npos);
  EXPECT(output.find("keeps old versions") != std::string::npos);
  EXPECT(!RunSoakTest(lab.target(), SmallSoak()));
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
