// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
//   revoked_test s3://bucket/prefix/
#include "hardware/hardware_tests.h"
#include "session.h"
#include "util.h"

namespace verbs3 {
namespace {

bool Test(int argc, char** argv) {
  if (argc != 2) {
    throw Error("usage: revoked_test s3://bucket/prefix/");
  }
  const S3Url parent = ParseTestPrefix(argv[1]);
  const Session session(Options{});
  return RunRevokedTest({session.s3, session.nics, *session.rdma, parent});
}

}  // namespace
}  // namespace verbs3

int main(int argc, char** argv) {
  return verbs3::HardwareTestMain("revoked_test",
                                  [&] { return verbs3::Test(argc, argv); });
}
