// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What verbs3 believes about the memory of this machine is what the kernel
// says, and nothing is made up if the kernel doesn't say it.  W14.02
#include "memory_limits.h"

#include <sched.h>

#include <cstdint>
#include <cstdio>
#include <optional>
#include <sstream>
#include <string>

#include "buffer.h"
#include "support/locked_memory.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

// Returns the result as text, so that a failed check can show it.
std::string Available(const std::string& meminfo) {
  std::istringstream input(meminfo);
  const std::optional<uint64_t> bytes = ParseAvailableMemory(input);
  return bytes ? std::to_string(*bytes) : "unknown";
}

TEST(TheAvailableMemoryIsFoundInEveryPlace) {
  const std::string total = "MemTotal:       131536092 kB\n";
  const std::string available = "MemAvailable:   100 kB\n";
  const std::string pages = "HugePages_Total:       7\n";
  EXPECT_EQ(Available(total + available + pages), "102400");
  EXPECT_EQ(Available(available + total), "102400");
  EXPECT_EQ(Available(pages + available), "102400");
  EXPECT_EQ(Available("MemAvailable: 0 kB"), "0");
  EXPECT_EQ(Available("MemAvailable: 18014398509481983 kB"),
            "18446744073709550592");
}

TEST(NoOtherNumberIsTakenForTheAvailableMemory) {
  for (const char* const meminfo :
       {"", "\n", "MemTotal: 131536092 kB\nMemFree: 77 kB\n",
        "MemTotal: 77 kB\nMemAvailable:\nBuffers: 88 kB\n",
        "MemAvailable: 77\n", "MemAvailable: 77 MB\n", "MemAvailable: x kB\n",
        "MemAvailable: -1 kB\n", "MemAvailable: 1.5 kB\n",
        "MemAvailable: 18014398509481984 kB\n",
        "MemAvailable: 99999999999999999999 kB\n", "MemAvailableX: 77 kB\n",
        "XMemAvailable: 77 kB\n"}) {
    if (const std::string found = Available(meminfo); found != "unknown") {
      EXPECT_EQ(meminfo + (" gives " + found), "unknown");
    }
  }
  EXPECT_EQ(Available("MemFree: 77 kB\n"), "unknown");
}

TEST(ThisMachineHasMemory) {
  EXPECT(CurrentMemoryLimits().available > 0);
  EXPECT(CurrentMemoryLimits().available < UINT64_MAX);
}

// Checks that CurrentMemoryLimits() finds a limit exactly if the kernel
// enforces one, and returns whether it does.
bool ExpectWhatTheKernelDoes() {
  constexpr uint64_t kLimit = kHugePage;
  SetLockLimit(kLimit);
  const uint64_t lockable = CurrentMemoryLimits().lockable;
  const Mapping buffer(2 * kHugePage);
  const bool limited = !TryToLock(buffer.data(), 2 * kHugePage);
  EXPECT_EQ(lockable, limited ? kLimit : UINT64_MAX);
  return limited;
}

// Who runs this test decides what has to come out: a user, root, or root in a
// container that lacks the capability.
TEST(TheLockLimitIsTheOneThatTheKernelEnforces) { ExpectWhatTheKernelDoes(); }

TEST(WithoutTheCapabilityEvenRootHasALimit) {
  DropLockPrivilege();
  EXPECT(ExpectWhatTheKernelDoes());
}

// There a process has every capability, but not for this limit.
TEST(AUserNamespaceDoesNotLiftTheLimit) {
  DropLockPrivilege();
  if (unshare(CLONE_NEWUSER) != 0) {
    std::puts("    This system doesn't allow a user namespace.");
  }
  EXPECT(ExpectWhatTheKernelDoes());
}

}  // namespace
}  // namespace verbs3
