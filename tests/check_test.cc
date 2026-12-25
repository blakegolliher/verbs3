// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The check command with a fake store and a fake NIC. That NIC has no counters,
// unless a test makes some.
#include "check.h"

#include <atomic>
#include <chrono>
#include <thread>

#include "cancel.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/fake_system.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

struct Fixture {
  FakeNic nic;
  FakeStore store{&nic};
  S3Config config = store.Config();
  std::vector<Nic> nics{1};
  std::string sysfs = "/nothing-here";

  CheckResult Check() {
    return CheckPath({config, nics, nic, {"bucket", "test/"}, 0, sysfs}, 0);
  }
};

TEST(EverythingWorks) {
  Fixture f;
  f.store.Put("test/mine", "stays");
  const CheckResult steps = f.Check();
  EXPECT_EQ(steps.failed, 0);
  EXPECT_EQ(steps.unknown, 2);  // no counters
  EXPECT_EQ(f.store.objects().size(), 1u);
  EXPECT_EQ(f.store.Count("PUT"), 1u);
  EXPECT_EQ(f.store.Count("HEAD"), 1u);
  EXPECT_EQ(f.store.Count("GET"), 2u);
  EXPECT_EQ(f.nic.live_registrations(), 0u);
}

Fault FaultFor(const StoreRequest& request, const std::string& method,
               const Fault& fault) {
  return request.method == method ? fault : Fault{};
}

// W13: the store may have the object although nobody said so.
TEST(ObjectIsDeletedAfterAnUploadWithoutAnAnswer) {
  Fixture f;
  Fault lost;
  lost.answer = false;
  f.store.set_faults(
      [&](const StoreRequest& r) { return FaultFor(r, "PUT", lost); });
  EXPECT_EQ(f.Check().failed, 1);
  EXPECT(f.store.objects().empty());
}

// The server can close a connection right when the next request goes out.
TEST(LostAnswerToAHarmlessRequestIsNoFailure) {
  for (const char* method : {"HEAD", "GET"}) {
    auto lost = std::make_shared<std::atomic<bool>>(false);
    Fault no_answer;
    no_answer.answer = false;
    Fixture f;
    f.store.set_faults([&, lost](const StoreRequest& r) {
      const bool harmless = r.headers.count("x-amz-rdma-token") == 0;
      return harmless && r.method == method && !lost->exchange(true) ? no_answer
                                                                     : Fault{};
    });
    EXPECT_EQ(f.Check().failed, 0);
    EXPECT(*lost);
  }
}

// The server can finish an upload after its connection is gone, and also after
// the object was deleted.
TEST(ObjectThatAppearsLateIsDeletedToo) {
  Fixture f;
  std::atomic<bool> late = false;
  f.store.set_faults([&](const StoreRequest& request) {
    Fault fault;
    if (request.method == "PUT") {
      fault.apply = false;
      fault.answer = false;
    } else if (request.method == "DELETE" && !late.exchange(true)) {
      fault.apply = false;
      f.store.Put(request.key, "stored after it was deleted");
    }
    return fault;
  });
  EXPECT_EQ(f.Check().failed, 1);
  EXPECT(late);
  EXPECT(f.store.objects().empty());
}

// W07.03: "RDMA works" isn't all that this command promises.
TEST(ObjectThatStaysIsReported) {
  struct Case {
    StoreReply reply;
    const char* reason;
  };
  const Case cases[] = {
      {{403, {}, "<Error><Code>AccessDenied</Code></Error>", {}},
       "AccessDenied"},
      {{204, {{"x-amz-delete-marker", "true"}}, "", {}}, "old versions"},
      {{204, {{"x-amz-version-id", "v8"}}, "", {}}, "old versions"}};
  for (const Case& c : cases) {
    Fixture f;
    Fault kept;
    kept.apply = false;
    kept.reply = c.reply;
    f.store.set_faults(
        [&](const StoreRequest& r) { return FaultFor(r, "DELETE", kept); });
    CheckResult steps;
    const std::string output = testing::OutputOf([&] { steps = f.Check(); });
    EXPECT_EQ(steps.failed, 0);
    EXPECT(steps.object_left);
    EXPECT(output.find("could not delete") != std::string::npos);
    EXPECT(output.find(c.reason) != std::string::npos);
  }
  Fixture f;
  EXPECT(!f.Check().object_left);
}

TEST(MissingDataIsNoticed) {
  Fixture f;
  Fault nothing_moved;
  nothing_moved.rdma_bytes = 0;
  f.store.set_faults(
      [&](const StoreRequest& r) { return FaultFor(r, "GET", nothing_moved); });
  EXPECT_EQ(f.Check().failed, 1);
  EXPECT(f.store.objects().empty());
  EXPECT_EQ(f.nic.live_registrations(), 0u);
}

// W17: a counter that doesn't move is a failure, unlike one that isn't there.
TEST(CountersHaveToMove) {
  for (const bool move : {true, false}) {
    FakeSystem system;
    system.AddGid("mlx5_0", 1, 1, "10.0.0.7", "ens0");
    Fixture f;
    f.nics = system.Nics();
    f.sysfs = system.root();
    const auto count = [&](const std::string& data, const std::string& requests,
                           int value) {
      system.SetCounter("mlx5_0", 1, "counters/" + data,
                        std::to_string(value * (1 << 20) / 4));
      system.SetCounter("mlx5_0", 1, "hw_counters/" + requests,
                        std::to_string(value));
    };
    count("port_xmit_data", "rx_read_requests", 1);
    count("port_rcv_data", "rx_write_requests", 1);
    f.store.set_faults([&](const StoreRequest& request) {
      if (move && request.headers.count("x-amz-rdma-token") > 0) {
        if (request.method == "PUT") {
          count("port_xmit_data", "rx_read_requests", 2);
        } else {
          count("port_rcv_data", "rx_write_requests", 2);
        }
      }
      return Fault{};
    });
    const CheckResult steps = f.Check();
    EXPECT_EQ(steps.failed, move ? 0 : 2);
    EXPECT_EQ(steps.unknown, 0);
  }
}

TEST(OnlyTheOwnVersionIsDeleted) {
  Fixture f;
  Fault versioned;
  versioned.reply = StoreReply{
      200,
      {{"x-amz-version-id", "v7"}, {"x-amz-rdma-reply", "200"}, {"etag", "e"}},
      "",
      {}};
  f.store.set_faults(
      [&](const StoreRequest& r) { return FaultFor(r, "PUT", versioned); });
  f.Check();
  bool found = false;
  for (const StoreRequest& request : f.store.log()) {
    if (request.method == "DELETE") {
      EXPECT_EQ(request.query.at("versionId"), "v7");
      found = true;
    }
  }
  EXPECT(found);
}

TEST(CtrlCEndsItAndTheObjectGoes) {
  for (const char* method : {"PUT", "GET"}) {
    Fault slow;
    slow.delay = std::chrono::milliseconds(700);
    Fixture f;
    f.store.set_faults([&](const StoreRequest& r) {
      if (r.method == method) {
        interrupted = true;
      }
      return FaultFor(r, method, slow);
    });
    EXPECT_ERROR(f.Check(), "interrupted");
    EXPECT(f.store.objects().empty());
    EXPECT_EQ(f.nic.live_registrations(), 0u);
    interrupted = false;
  }
}

}  // namespace
}  // namespace verbs3
