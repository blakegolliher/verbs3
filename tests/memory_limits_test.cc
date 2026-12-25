// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What verbs3 believes about the memory of this machine is what the kernel
// says, and nothing is made up if the kernel doesn't say it.
#include "memory_limits.h"

#include <linux/capability.h>
#include <sched.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <optional>
#include <sstream>
#include <string>

#include "buffer.h"
#include "support/locked_memory.h"
#include "support/privileges.h"
#include "support/testing.h"
#include "util.h"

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
    const std::string found = Available(meminfo);
    EXPECT_OR_SAY(found == "unknown", found + " comes from: " + meminfo);
  }
  EXPECT_EQ(Available("MemFree: 77 kB\n"), "unknown");
}

TEST(ThisMachineHasMemory) {
  EXPECT(CurrentMemoryLimits().available > 0);
  EXPECT(CurrentMemoryLimits().available < UINT64_MAX);
}

// Checks that CurrentMemoryLimits() finds a limit exactly if the kernel
// enforces one. Returns true if it does.
bool ExpectWhatTheKernelDoes() {
  constexpr uint64_t kLimit = kHugePageSize;
  SetLockLimit(kLimit);
  const uint64_t lockable = CurrentMemoryLimits().lockable;
  const Mapping buffer(2 * kHugePageSize);
  const bool limited = !TryToLock(buffer.data(), 2 * kHugePageSize);
  EXPECT_EQ(lockable, limited ? kLimit : UINT64_MAX);
  return limited;
}

// Who runs this test decides what has to come out: a user, root, or root in a
// container that lacks the capability.
TEST(TheLockLimitIsTheOneThatTheKernelEnforces) { ExpectWhatTheKernelDoes(); }

TEST(WithoutTheCapabilityEvenRootHasALimit) {
  DropPrivilege(CAP_IPC_LOCK);
  EXPECT(ExpectWhatTheKernelDoes());
}

// There a process has every capability, but not for this limit.
TEST(AUserNamespaceDoesNotLiftTheLimit) {
  DropPrivilege(CAP_IPC_LOCK);
  if (unshare(CLONE_NEWUSER) != 0) {
    // Some containers forbid it, and a process with several threads, like that
    // of ThreadSanitizer, never can.
    testing::Skip(
        StrFormat("can't enter a user namespace: %s", std::strerror(errno)));
  }
  EXPECT(ExpectWhatTheKernelDoes());
}

}  // namespace
}  // namespace verbs3
