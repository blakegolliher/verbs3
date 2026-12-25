// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Stand-ins for libibverbs and libmlx5, which are libraries with the same file
// names. They have one NIC, and remember what exists on it.
#ifndef VERBS3_TESTS_SUPPORT_FAKE_VERBS_H_
#define VERBS3_TESTS_SUPPORT_FAKE_VERBS_H_

#include <infiniband/mlx5dv.h>
#include <infiniband/verbs.h>

#include <cstdint>
#include <string>
#include <vector>

namespace verbs3 {

// One call of ibv_modify_qp().
struct TargetStep {
  ibv_qp_attr attributes = {};
  // Which of the attributes count.
  int mask = 0;
};

// The state of the NIC and of its two libraries.
struct FakeVerbs {
  // ---- What the test decides ----

  // The function that fails, such as "ibv_open_device", and with which error.
  // 0: without saying why.
  std::string failing_function;
  int error = 0;
  // How many calls of this function succeed before the first one fails.
  int working_calls = 0;
  bool is_mlx5 = true;
  // The only entry in the GID table that isn't zero.
  std::string ipv4 = "10.0.0.7";
  int gid_index = 3;

  // ---- What happened ----

  // The functions that have to release what exists now, oldest first.
  std::vector<std::string> existing;
  // The functions that released something, in order.
  std::vector<std::string> released;
  // What couldn't be released. Tools that look for leaks find it here.
  std::vector<const void*> unreleased;
  uint32_t dc_key = 0;
  // How the targets were set up, oldest first.
  std::vector<TargetStep> steps;
  // Of the last registration.
  int access = 0;
};

inline constexpr uint16_t kFakeLid = 7;
inline constexpr uint32_t kFakeTarget = 0xa88d;
// The key of the first registration. Each one after it has the next key.
inline constexpr uint32_t kFirstFakeKey = 0x2abd0;

// Returns the state, which both libraries share.
FakeVerbs& TheFakeVerbs();

// Returns true if this function has to fail now, and sets errno.
bool HasToFail(const std::string& function);

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_FAKE_VERBS_H_
