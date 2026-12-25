// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// How verbs3 uses libibverbs and libmlx5, with stand-ins for both: what it asks
// for, that every failure has a clear message, and that nothing is left over.
// tests/cli/test_rdma_libraries.py is about libraries that are missing or too
// old.
#include "rdma.h"

#include <infiniband/verbs.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "nic.h"
#include "protocol.h"
#include "support/fake_verbs.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

// What still exists after the setup, in the order in which it is released. That
// is the opposite of the order in which it is created.
constexpr const char* kReleasedAtTheEnd[] = {
    "ibv_destroy_qp", "ibv_destroy_srq", "ibv_destroy_cq", "ibv_dealloc_pd",
    "ibv_close_device"};

Nic MakeNic() {
  Nic nic;
  nic.ibdev = "mlx5_0";
  nic.ipv4 = "10.0.0.7";
  nic.gid_index = 3;
  return nic;
}

// Opens that NIC.
std::unique_ptr<Rdma> Open(const RdmaSettings& settings = {}) {
  return OpenRdma({MakeNic()}, settings);
}

// Returns "text text ".
std::string Joined(const std::vector<std::string>& texts) {
  std::string all;
  for (const std::string& text : texts) {
    all += text + " ";
  }
  return all;
}

TEST(EverythingIsReleasedInOppositeOrder) {
  FakeVerbs& verbs = TheFakeVerbs();
  {
    const std::unique_ptr<Rdma> rdma = Open();
    EXPECT_EQ(Joined(verbs.released), "ibv_free_device_list ");
    EXPECT_EQ(verbs.existing.size(), std::size(kReleasedAtTheEnd));
    verbs.released.clear();
  }
  EXPECT_EQ(Joined(verbs.existing), "");
  EXPECT_EQ(Joined(verbs.released), Joined({std::begin(kReleasedAtTheEnd),
                                            std::end(kReleasedAtTheEnd)}));
}

TEST(EveryStepThatFailsIsNamedAndLeavesNothing) {
  const struct {
    const char* function;
    int working_calls;
    const char* message;
  } cases[] = {
      {"ibv_get_device_list", 0, "could not list the RDMA devices"},
      {"ibv_open_device", 0, "could not open the device"},
      {"ibv_query_port", 0, "could not query port 1"},
      {"ibv_query_gid", 0, "there is no GID 3 on port 1"},
      {"ibv_alloc_pd", 0, "could not allocate a protection domain"},
      {"ibv_create_cq", 0, "could not create a completion queue"},
      {"ibv_create_srq", 0, "could not create a receive queue"},
      {"mlx5dv_create_qp", 0, "could not create a DC target"},
      {"ibv_modify_qp", 0, "could not activate a DC target"},
      {"ibv_modify_qp", 1, "could not activate a DC target"},
  };
  FakeVerbs& verbs = TheFakeVerbs();
  for (const auto& test_case : cases) {
    verbs.failing_function = test_case.function;
    verbs.working_calls = test_case.working_calls;
    verbs.error = EPERM;
    EXPECT_ERROR(Open(), std::string("RDMA NIC mlx5_0: ") + test_case.message);
    EXPECT_EQ(Joined(verbs.existing), "");
    verbs.working_calls = test_case.working_calls;
    EXPECT_ERROR(Open(), "Operation not permitted");
  }
}

// Most functions don't promise to say why they failed.
TEST(AnOldErrorIsNotTheReason) {
  TheFakeVerbs().failing_function = "ibv_alloc_pd";
  errno = ENOSPC;
  const std::string message = testing::ErrorOf([] { Open(); });
  EXPECT_EQ(message, "RDMA NIC mlx5_0: could not allocate a protection domain");
}

TEST(TheNicHasToBeTheRightOne) {
  FakeVerbs& verbs = TheFakeVerbs();
  Nic nic = MakeNic();
  nic.ibdev = "mlx5_1";
  EXPECT_ERROR(OpenRdma({nic}, {}), "mlx5_1: there is no such RDMA device");
  nic = MakeNic();
  nic.gid_index = 4;
  EXPECT_ERROR(OpenRdma({nic}, {}), "there is no GID 4 on port 1");
  verbs.ipv4 = "10.0.0.8";
  EXPECT_ERROR(Open(), "GID 3 on port 1 is no longer that of 10.0.0.7");
  verbs.is_mlx5 = false;
  EXPECT_ERROR(Open(), "not supported by mlx5");
  EXPECT_EQ(Joined(verbs.existing), "");
}

TEST(TheTargetHasWhatTheServerNeeds) {
  Open();
  EXPECT_EQ(TheFakeVerbs().dc_key, kDefaultDcKey);
  const std::vector<TargetStep>& steps = TheFakeVerbs().steps;
  EXPECT_EQ(steps.size(), 2U);

  // An attribute that isn't in the mask has no effect, whatever its value is.
  const TargetStep& init = steps.at(0);
  EXPECT_EQ(init.attributes.qp_state, IBV_QPS_INIT);
  EXPECT_EQ(init.mask, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT |
                           IBV_QP_ACCESS_FLAGS);
  EXPECT_EQ(init.attributes.pkey_index, 0);
  EXPECT_EQ(int{init.attributes.port_num}, 1);
  EXPECT_EQ(init.attributes.qp_access_flags,
            unsigned{IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE});

  const TargetStep& ready = steps.at(1);
  EXPECT_EQ(ready.attributes.qp_state, IBV_QPS_RTR);
  EXPECT_EQ(ready.mask,
            IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_MIN_RNR_TIMER);
  EXPECT_EQ(ready.attributes.path_mtu, IBV_MTU_1024);
  const ibv_ah_attr& address = ready.attributes.ah_attr;
  EXPECT_EQ(int{address.is_global}, 1);
  EXPECT_EQ(int{address.port_num}, 1);
  EXPECT_EQ(int{address.grh.sgid_index}, 3);
  EXPECT_EQ(int{address.grh.hop_limit}, 64);
}

TEST(TheTrafficClassOfTheSystemWins) {
  const struct {
    std::optional<int> of_system;
    bool is_unclear;
    std::optional<int> of_user;
    int used;
    const char* description;
  } cases[] = {
      {std::nullopt, false, std::nullopt, 0,
       "0 (DSCP 0, the system sets none)"},
      {std::nullopt, false, 106, 106, "106 (DSCP 26)"},
      {106, false, std::nullopt, 106, "106 (DSCP 26, set by the system)"},
      {106, false, 106, 106, "106 (DSCP 26, set by the system)"},
      {106, false, 8, 106,
       "106 (DSCP 26, set by the system, so --traffic-class 8 has no effect)"},
      {0, false, 8, 0,
       "0 (DSCP 0, set by the system, so --traffic-class 8 has no effect)"},
      {std::nullopt, true, 8, 8,
       "8 (DSCP 2, but the system sets one that isn't clear)"},
  };
  for (const auto& test_case : cases) {
    Nic nic = MakeNic();
    nic.traffic_class = test_case.of_system;
    nic.has_unclear_traffic_class = test_case.is_unclear;
    RdmaSettings settings;
    settings.traffic_class = test_case.of_user;
    const std::unique_ptr<Rdma> rdma = OpenRdma({nic}, settings);
    const ibv_qp_attr& target = TheFakeVerbs().steps.back().attributes;
    EXPECT_EQ(int{target.ah_attr.grh.traffic_class}, test_case.used);
    EXPECT_EQ(rdma->Describe(),
              std::string("mlx5_0 traffic class ") + test_case.description);
    EXPECT_EQ(rdma->Mtu(0), 1024);
  }
}

// ---- Buffers ----

TEST(TheTokenDescribesTheBuffer) {
  RdmaSettings settings;
  settings.dc_key = 0x1234;
  const std::unique_ptr<Rdma> rdma = OpenRdma({MakeNic(), MakeNic()}, settings);
  EXPECT_EQ(rdma->Describe().substr(rdma->Describe().rfind(',')),
            ", DC key 0x1234");
  std::string memory(8192, '\0');
  const std::unique_ptr<RdmaBuffer> buffer =
      rdma->RegisterBuffer(memory.data(), memory.size());
  EXPECT_EQ(TheFakeVerbs().access, IBV_ACCESS_LOCAL_WRITE |
                                       IBV_ACCESS_REMOTE_READ |
                                       IBV_ACCESS_REMOTE_WRITE);
  for (const uint32_t nic : {0U, 1U}) {
    const TokenInfo token =
        ParseToken(buffer->Token(/*offset=*/4096, /*size=*/100, nic)).value();
    EXPECT_EQ(token.address, reinterpret_cast<uintptr_t>(memory.data()) + 4096);
    EXPECT_EQ(token.size, 100U);
    EXPECT_EQ(token.rkey, kFirstFakeKey + nic);
    EXPECT_EQ(token.lid, kFakeLid);
    EXPECT_EQ(token.dct_number, kFakeTarget);
    EXPECT(token.gid == GidOf("10.0.0.7"));
  }
}

TEST(ThereIsNoTokenForOtherMemory) {
  const std::unique_ptr<Rdma> rdma = Open();
  std::string memory(8192, '\0');
  const std::unique_ptr<RdmaBuffer> buffer =
      rdma->RegisterBuffer(memory.data(), memory.size());
  EXPECT(!buffer->Token(0, 8192, 0).empty());
  EXPECT(!buffer->Token(8191, 1, 0).empty());
  const struct {
    uint64_t offset;
    uint64_t size;
    size_t nic;
  } cases[] = {{0, 0, 0},    {0, 8193, 0},       {1, 8192, 0},
               {8192, 1, 0}, {UINT64_MAX, 2, 0}, {8193, 0, 0},
               {0, 8192, 1}, {0, UINT64_MAX, 0}};
  for (const auto& test_case : cases) {
    EXPECT_ERROR(buffer->Token(test_case.offset, test_case.size, test_case.nic),
                 "no RDMA token");
  }
}

TEST(AFailedRegistrationLeavesNothing) {
  FakeVerbs& verbs = TheFakeVerbs();
  const std::unique_ptr<Rdma> rdma = OpenRdma({MakeNic(), MakeNic()}, {});
  std::string memory(8192, '\0');
  const size_t before = verbs.existing.size();
  verbs.failing_function = "ibv_reg_mr";
  verbs.error = ENOMEM;
  verbs.working_calls = 1;  // The one with the first NIC.
  EXPECT_ERROR(rdma->RegisterBuffer(memory.data(), memory.size()),
               "could not register a 8.0 KiB buffer (is the limit for locked "
               "memory too low? See ulimit -l): Cannot allocate memory");
  EXPECT_EQ(verbs.existing.size(), before);
  EXPECT_EQ(verbs.released.back(), "ibv_dereg_mr");
}

TEST(RevokeEndsTheAccessThroughEveryNic) {
  FakeVerbs& verbs = TheFakeVerbs();
  const std::unique_ptr<Rdma> rdma = OpenRdma({MakeNic(), MakeNic()}, {});
  const size_t before = verbs.existing.size();
  std::string memory(8192, '\0');
  std::unique_ptr<RdmaBuffer> buffer =
      rdma->RegisterBuffer(memory.data(), memory.size());
  EXPECT_EQ(verbs.existing.size(), before + 2);
  buffer->Revoke();
  EXPECT_EQ(verbs.existing.size(), before);
  EXPECT_ERROR(buffer->Token(0, 1, 0), "no RDMA token");
  verbs.released.clear();
  buffer.reset();  // Nothing is left for it to release.
  EXPECT_EQ(Joined(verbs.released), "");
}

// Then the server may still have access, and nobody must believe otherwise.
TEST(RevokeSaysIfTheAccessDidNotEnd) {
  FakeVerbs& verbs = TheFakeVerbs();
  const std::unique_ptr<Rdma> rdma = Open();
  std::string memory(8192, '\0');
  const std::unique_ptr<RdmaBuffer> buffer =
      rdma->RegisterBuffer(memory.data(), memory.size());
  verbs.failing_function = "ibv_dereg_mr";
  verbs.error = EBUSY;
  EXPECT_ERROR(buffer->Revoke(),
               "could not end the access to a buffer: Device or resource busy");
  EXPECT_EQ(verbs.existing.back(), "ibv_dereg_mr");
  verbs.failing_function = "";
  buffer->Revoke();
  EXPECT(verbs.existing.back() != "ibv_dereg_mr");
}

// A destructor can't report this, and must not end the program.
TEST(DestructorsIgnoreErrors) {
  FakeVerbs& verbs = TheFakeVerbs();
  std::string memory(8192, '\0');
  std::vector<std::string> functions(std::begin(kReleasedAtTheEnd),
                                     std::end(kReleasedAtTheEnd));
  functions.emplace_back("ibv_dereg_mr");
  for (const std::string& function : functions) {
    verbs.existing.clear();
    verbs.failing_function = "";
    std::unique_ptr<Rdma> rdma = Open();
    std::unique_ptr<RdmaBuffer> buffer =
        rdma->RegisterBuffer(memory.data(), memory.size());
    verbs.failing_function = function;
    verbs.error = EBUSY;
    buffer.reset();
    rdma.reset();
    EXPECT_EQ(Joined(verbs.existing), function + " ");
  }
}

}  // namespace
}  // namespace verbs3
