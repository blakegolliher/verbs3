// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Usage: faults_test s3://bucket/prefix/ [nics]
#include "hardware/faults.h"
#include "hardware/hardware_tests.h"
#include "options.h"
#include "s3_url.h"
#include "session.h"
#include "util.h"

namespace verbs3 {
namespace {

bool Test(int argc, char** argv) {
  if (argc != 2 && argc != 3) {
    throw Error("usage: faults_test s3://bucket/prefix/ [nics]");
  }
  const S3Url parent = ParseTestPrefix(argv[1]);
  Options options;
  options.nics = argc == 3 ? argv[2] : "";
  const Session session(options);
  return RunFaultsTest(TargetOf(session, parent), FaultsSettings());
}

}  // namespace
}  // namespace verbs3

int main(int argc, char** argv) {
  return verbs3::HardwareTestMain("faults_test",
                                  [&] { return verbs3::Test(argc, argv); });
}
