// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
//   revoked_test s3://bucket/prefix/
#include "hardware/hardware_tests.h"
#include "session.h"
#include "util.h"

int main(int argc, char** argv) {
  return verbs3::HardwareTestMain("revoked_test", [&] {
    if (argc != 2) {
      throw Error("usage: revoked_test s3://bucket/prefix/");
    }
    const S3Url parent = verbs3::ParseTestPrefix(argv[1]);
    const Session session(Options{}, true);
    return verbs3::RunRevokedTest(
        {session.s3, session.nics, *session.rdma, parent});
  });
}
