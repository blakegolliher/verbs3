// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The check command with a fake store and a fake NIC. That NIC has no counters,
// so the two steps that look at them always fail here.
#include "check.h"

#include <chrono>
#include <thread>

#include "cancel.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

constexpr int kCounterSteps = 2;

struct Fixture {
  FakeNic nic;
  FakeStore store{&nic};
  S3Config config = store.Config();
  std::vector<Nic> nics{1};

  int Check() {
    return checkPath({config, nics, nic, {"bucket", "test/"}, 0}, 0);
  }
};

TEST(EverythingWorks) {
  Fixture f;
  f.store.Put("test/mine", "stays");
  EXPECT_EQ(f.Check(), kCounterSteps);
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
  EXPECT_EQ(f.Check(), 1);
  EXPECT(f.store.objects().empty());
  EXPECT_EQ(f.store.Count("DELETE"), 1u);
}

TEST(MissingDataIsNoticed) {
  Fixture f;
  Fault nothing_moved;
  nothing_moved.rdma_bytes = 0;
  f.store.set_faults(
      [&](const StoreRequest& r) { return FaultFor(r, "GET", nothing_moved); });
  EXPECT_EQ(f.Check(), kCounterSteps + 1);
  EXPECT(f.store.objects().empty());
  EXPECT_EQ(f.nic.live_registrations(), 0u);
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
    Fixture f;
    Fault slow;
    slow.delay = std::chrono::milliseconds(700);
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
