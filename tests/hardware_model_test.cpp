// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the hardware tests do to a bucket, modeled with a fake store and a fake
// NIC. This shows that they delete only their own objects and that they can't
// pass without doing their work. It proves nothing about RDMA.  W01.01-W01.03
#include <thread>

#include "hardware/hardware_tests.h"
#include "hardware/owned_objects.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/testing.h"

namespace verbs3 {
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
  Lab lab;
  std::atomic<int> uploads{0};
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
    // Deleting a key that it claimed but never wrote is harmless.
    writes += IsWrite(request) && request.method != "DELETE";
  }
  EXPECT_EQ(writes, 0u);
  EXPECT(lab.OnlyForeignLeft());
}

TEST(FaultsTestFailsIfAFaultGoesUnnoticed) {
  // The negative control: bad tokens work here, so nothing can be noticed.
  Lab lab;
  lab.nic.unprotected = true;
  EXPECT(!RunFaultsTest(lab.target(), SmallFaults()));
  EXPECT(lab.OnlyForeignLeft());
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
