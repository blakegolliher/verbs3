// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The test of a single path between this machine and the server.
#ifndef VERBS3_PATH_CHECK_H_
#define VERBS3_PATH_CHECK_H_

#include <cstddef>
#include <string>
#include <vector>

#include "nic.h"
#include "rdma.h"
#include "s3_config.h"
#include "s3_url.h"

namespace verbs3 {

// The names of all test objects start with this, below what the user named.
inline constexpr char kCheckKeyStart[] = "verbs3-check-";

// What to test. What the pointers point to must outlive the test.
struct CheckTarget {
  // None of these three may be null.
  const S3Config* s3 = nullptr;
  // Path::nic is an index of this.
  const std::vector<Nic>* nics = nullptr;
  Rdma* rdma = nullptr;
  // The test object gets a random name below this.
  S3Url parent;
  // See Options::verbose.
  int verbose = 0;
  // Where the counters of the NICs are. Only tests have another one.
  std::string sysfs = "/sys";
};

// How many steps of a test didn't pass, and what is left of it.
struct CheckResult {
  // Steps with a wrong result.
  int failed = 0;
  // Steps that could not be done, because the NIC has no counters.
  int unknown = 0;
  // True if the test object could not be deleted.
  bool object_left = false;
};

// Uploads, checks and downloads one object over one path, and deletes it again.
// Prints every step. Throws Error if there is no way to go on, or Interrupted.
CheckResult CheckPath(const CheckTarget& target, size_t path_index);

}  // namespace verbs3

#endif  // VERBS3_PATH_CHECK_H_
