// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_CHECK_H_
#define VERBS3_CHECK_H_

#include <cstddef>
#include <string>
#include <vector>

#include "nic.h"
#include "rdma.h"
#include "s3_config.h"
#include "s3_url.h"

namespace verbs3 {

struct CheckTarget {
  const S3Config& s3;
  const std::vector<Nic>& nics;
  Rdma& rdma;
  S3Url parent;  // the test object gets a random name below this
  int verbose = 0;
  std::string sysfs = "/sys";  // where the counters of the NICs are
};
struct CheckResult {
  int failed = 0;
  // steps that could not be done. So far, only a NIC without counters is a
  // reason for that.
  int unknown = 0;
  bool object_left = false;  // it could not be deleted
};
// Uploads, checks and downloads one object over one path, and deletes it again.
// Prints every step. Throws Error if there is no way to go on, and Interrupted.
CheckResult CheckPath(const CheckTarget& target, size_t path);

}  // namespace verbs3

#endif  // VERBS3_CHECK_H_
