// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The check command with a fake store and a fake NIC.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "cancel.h"
#include "nic.h"
#include "path_check.h"
#include "s3_config.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/fake_system.h"
#include "support/testing.h"
#include "util.h"

namespace verbs3 {
namespace {

// One path to a store, with a NIC that has no counters.
class Fixture {
 public:
  Fixture() : store_(&nic_), config_(store_.Config()), nics_(1) {}
  Fixture(const Fixture&) = delete;
  Fixture& operator=(const Fixture&) = delete;

  FakeNic& nic() { return nic_; }
  FakeStore& store() { return store_; }
  // Uses the NICs of this system, with their counters.
  void UseSystem(const FakeSystem& system) {
    nics_ = system.Nics();
    sysfs_ = system.root();
  }

  CheckResult Check() {
    return CheckPath({.s3 = &config_,
                      .nics = &nics_,
                      .rdma = &nic_,
                      .parent = {.bucket = "bucket", .key = "test/"},
                      .sysfs = sysfs_},
                     /*path_index=*/0);
  }

 private:
  FakeNic nic_;
  FakeStore store_;
  const S3Config config_;
  std::vector<Nic> nics_;
  std::string sysfs_ = "/nothing-here";
};

TEST(EverythingWorks) {
  Fixture fixture;
  fixture.store().Put("test/mine", "stays");
  const CheckResult result = fixture.Check();
  EXPECT_EQ(result.failed, 0);
  EXPECT_EQ(result.unconfirmed, 2);  // There are no counters.
  EXPECT_EQ(fixture.store().objects().size(), 1U);
  EXPECT_EQ(fixture.store().Count("PUT"), 1U);
  EXPECT_EQ(fixture.store().Count("HEAD"), 1U);
  EXPECT_EQ(fixture.store().Count("GET"), 2U);
  EXPECT_EQ(fixture.nic().live_registrations(), 0U);
}

// Lets this happen to every request with this method, and to no other.
void SetFaultFor(const std::string& method, const Fault& fault,
                 FakeStore& store) {
  store.set_faults([method, fault](const StoreRequest& request) {
    return request.method == method ? fault : Fault();
  });
}

// The store may have the object although nobody said so.
TEST(ObjectIsDeletedAfterAnUploadWithoutAnAnswer) {
  Fixture fixture;
  Fault lost;
  lost.answer = false;
  SetFaultFor("PUT", lost, fixture.store());
  EXPECT_EQ(fixture.Check().failed, 1);
  EXPECT(fixture.store().objects().empty());
}

// The server can close a connection right when the next request goes out.
TEST(LostAnswerToAHarmlessRequestIsNoFailure) {
  for (const char* method : {"HEAD", "GET"}) {
    const auto lost = std::make_shared<std::atomic<bool>>(false);
    Fault no_answer;
    no_answer.answer = false;
    Fixture fixture;
    fixture.store().set_faults([&, lost](const StoreRequest& request) {
      const bool is_harmless = !request.headers.contains("x-amz-rdma-token");
      return is_harmless && request.method == method && !lost->exchange(true)
                 ? no_answer
                 : Fault();
    });
    EXPECT_EQ(fixture.Check().failed, 0);
    EXPECT(*lost);
  }
}

// That says nothing about RDMA.
TEST(BusyServerIsAskedAgain) {
  for (const char* method : {"PUT", "HEAD", "GET"}) {
    Fixture fixture;
    std::atomic<int> count = 0;
    fixture.store().set_faults([&](const StoreRequest& request) {
      Fault busy;
      // Every other request, so that both downloads get one.
      if (request.method == method && count++ % 2 == 0) {
        busy.apply = false;
        busy.reply = EmptyReply(503);
        busy.reply->body = "<Error><Code>SlowDown</Code></Error>";
      }
      return busy;
    });
    CheckResult result;
    const std::string output =
        testing::OutputOf([&] { result = fixture.Check(); });
    EXPECT_EQ(result.failed, 0);
    EXPECT(count > 1);
    EXPECT_CONTAINS(output, "HTTP 503");
    EXPECT_CONTAINS(output, "asking again");
    EXPECT(fixture.store().objects().empty());
    EXPECT_EQ(fixture.nic().live_registrations(), 0U);
  }
}

// It is no proof if RDMA works only now and then.
TEST(FailedRdmaGetsNoSecondChance) {
  for (const char* method : {"PUT", "GET"}) {
    Fixture fixture;
    std::atomic<int> count = 0;
    fixture.store().set_faults([&](const StoreRequest& request) {
      Fault broken;
      if (request.method == method && count++ == 0) {
        broken.apply = false;
        broken.reply = EmptyReply(500);
        broken.reply->body = "<Error><Code>InternalError</Code></Error>";
      }
      return broken;
    });
    EXPECT_EQ(fixture.Check().failed, 1);
  }
}

// The server can finish an upload after its connection is gone, and also after
// the object was deleted.
TEST(ObjectThatAppearsLateIsDeletedToo) {
  std::atomic<bool> has_appeared = false;
  Fixture fixture;
  fixture.store().set_faults([&](const StoreRequest& request) {
    Fault fault;
    if (request.method == "PUT") {
      fault.apply = false;
      fault.answer = false;
    } else if (request.method == "DELETE" && !has_appeared.exchange(true)) {
      fault.apply = false;
      fixture.store().Put(request.key, "stored after it was deleted");
    }
    return fault;
  });
  CheckResult result;
  const std::string output =
      testing::OutputOf([&] { result = fixture.Check(); });
  EXPECT_EQ(result.failed, 1);
  EXPECT_CONTAINS(output, "If the server still stores it later");
  EXPECT(has_appeared);
  EXPECT(fixture.store().objects().empty());
}

// "RDMA works" isn't all that this command promises.
TEST(ObjectThatStaysIsReported) {
  const struct {
    int status;
    StringMap headers;
    const char* body;
    const char* reason;
  } cases[] = {
      {403, {}, "<Error><Code>AccessDenied</Code></Error>", "AccessDenied"},
      {204, {{"x-amz-delete-marker", "true"}}, "", "old versions"},
      {204, {{"x-amz-version-id", "v8"}}, "", "old versions"}};
  for (const auto& test_case : cases) {
    Fault kept;
    kept.apply = false;
    kept.reply = EmptyReply(test_case.status);
    kept.reply->headers = test_case.headers;
    kept.reply->body = test_case.body;
    Fixture fixture;
    SetFaultFor("DELETE", kept, fixture.store());
    CheckResult result;
    const std::string output =
        testing::OutputOf([&] { result = fixture.Check(); });
    EXPECT_EQ(result.failed, 0);
    EXPECT(result.object_left);
    EXPECT_CONTAINS(output, "could not delete");
    EXPECT_CONTAINS(output, test_case.reason);
  }
  Fixture fixture;
  EXPECT(!fixture.Check().object_left);
}

// All bytes are right, but the server says that this is a part of something.
TEST(PlainDownloadHasToBeTheWholeObject) {
  Fixture fixture;
  FakeStore& store = fixture.store();
  store.set_faults([&store](const StoreRequest& request) {
    Fault partial;
    if (request.method == "GET" &&
        !request.headers.contains("x-amz-rdma-token")) {
      partial.reply = EmptyReply(206);
      partial.reply->body = store.objects().at(request.key);
    }
    return partial;
  });
  const std::string output =
      testing::OutputOf([&fixture] { EXPECT_EQ(fixture.Check().failed, 1); });
  EXPECT_CONTAINS(output, "HTTP 206 instead of 200");
}

TEST(MissingDataIsNoticed) {
  Fixture fixture;
  Fault nothing_moved;
  nothing_moved.rdma_bytes = 0;
  SetFaultFor("GET", nothing_moved, fixture.store());
  EXPECT_EQ(fixture.Check().failed, 1);
  EXPECT(fixture.store().objects().empty());
  EXPECT_EQ(fixture.nic().live_registrations(), 0U);
}

// A second problem must not hide the first one.
TEST(TheReasonIsShownAlsoIfTheBufferCannotBeRetired) {
  for (const char* method : {"PUT", "GET"}) {
    Fault broken;
    broken.reply = EmptyReply(500);
    broken.reply->body = "<Error><Code>InternalError</Code></Error>";
    Fixture fixture;
    SetFaultFor(method, broken, fixture.store());
    // The buffer of the upload before a download can still be released.
    fixture.nic().set_revocations_until_failure(0);
    const std::string output = testing::OutputOf([&fixture] {
      EXPECT_ERROR(fixture.Check(), "injected revocation failure");
    });
    EXPECT_CONTAINS(output, "InternalError");
    EXPECT(fixture.store().objects().empty());
  }
}

// A counter that doesn't move is a failure, unlike one that isn't there.
TEST(CountersHaveToMove) {
  for (const bool has_moved : {true, false}) {
    FakeSystem system;
    system.AddGid("mlx5_0", 1, 1, "10.0.0.7", "ens0");
    // Sets the counters to so many requests of 1 MiB. Data is counted in words
    // of 4 bytes.
    const auto count = [&system](const std::string& data,
                                 const std::string& requests, uint64_t value) {
      system.SetCounter("mlx5_0", 1, "counters/" + data,
                        std::to_string(value * kMib / 4));
      system.SetCounter("mlx5_0", 1, "hw_counters/" + requests,
                        std::to_string(value));
    };
    Fixture fixture;
    fixture.UseSystem(system);
    count("port_xmit_data", "rx_read_requests", 1);
    count("port_rcv_data", "rx_write_requests", 1);
    fixture.store().set_faults([&](const StoreRequest& request) {
      if (has_moved && request.headers.contains("x-amz-rdma-token")) {
        if (request.method == "PUT") {
          count("port_xmit_data", "rx_read_requests", 2);
        } else {
          count("port_rcv_data", "rx_write_requests", 2);
        }
      }
      return Fault();
    });
    const CheckResult result = fixture.Check();
    EXPECT_EQ(result.failed, has_moved ? 0 : 2);
    EXPECT_EQ(result.unconfirmed, 0);
  }
}

TEST(OnlyTheOwnVersionIsDeleted) {
  Fixture fixture;
  Fault versioned;
  versioned.reply = EmptyReply(200);
  versioned.reply->headers = {
      {"x-amz-version-id", "v7"}, {"x-amz-rdma-reply", "200"}, {"etag", "e"}};
  SetFaultFor("PUT", versioned, fixture.store());
  fixture.Check();
  bool is_deleted = false;
  for (const StoreRequest& request : fixture.store().log()) {
    if (request.method == "DELETE") {
      EXPECT_EQ(request.query.at("versionId"), "v7");
      is_deleted = true;
    }
  }
  EXPECT(is_deleted);
}

TEST(CtrlCEndsItAndTheObjectGoes) {
  Fault slow;
  slow.delay = std::chrono::milliseconds(700);
  for (const char* method : {"PUT", "GET"}) {
    Fixture fixture;
    fixture.store().set_faults([&](const StoreRequest& request) {
      if (request.method != method) {
        return Fault();
      }
      interrupted = true;
      return slow;
    });
    EXPECT_ERROR(fixture.Check(), "interrupted");
    EXPECT(fixture.store().objects().empty());
    EXPECT_EQ(fixture.nic().live_registrations(), 0U);
    interrupted = false;
  }
}

}  // namespace
}  // namespace verbs3
