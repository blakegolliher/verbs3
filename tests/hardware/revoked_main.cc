// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Usage: revoked_test s3://bucket/prefix/ [nics]
#include "hardware/hardware_tests.h"
#include "hardware/revoked.h"
#include "options.h"
#include "s3_url.h"
#include "session.h"
#include "util.h"

namespace verbs3 {
namespace {

bool Test(int argc, char** argv) {
  if (argc != 2 && argc != 3) {
    throw Error("usage: revoked_test s3://bucket/prefix/ [nics]");
  }
  const S3Url parent = ParseTestPrefix(argv[1]);
  Options options;
  options.nics = argc == 3 ? argv[2] : "";
  const Session session(options);
  return RunRevokedTest(TargetOf(session, parent));
}

}  // namespace
}  // namespace verbs3

int main(int argc, char** argv) {
  return verbs3::HardwareTestMain("revoked_test",
                                  [&] { return verbs3::Test(argc, argv); });
}
