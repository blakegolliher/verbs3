// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "support/privileges.h"

#include <linux/capability.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>

#include "util.h"

namespace verbs3 {

void DropPrivilege(int capability) {
  __user_cap_header_struct header = {_LINUX_CAPABILITY_VERSION_3, 0};
  __user_cap_data_struct sets[_LINUX_CAPABILITY_U32S_3] = {};
  if (syscall(SYS_capget, &header, sets) != 0) {
    ThrowSystemError(errno, "capget");
  }
  const auto mask = static_cast<uint32_t>(CAP_TO_MASK(capability));
  sets[CAP_TO_INDEX(capability)].effective &= ~mask;
  if (syscall(SYS_capset, &header, sets) != 0) {
    ThrowSystemError(errno, "capset");
  }
}

}  // namespace verbs3
