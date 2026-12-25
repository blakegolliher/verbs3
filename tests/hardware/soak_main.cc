// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Usage: soak_test s3://bucket/prefix/ <seconds> [nics]
#include <cstdio>

#include "hardware/hardware_tests.h"
#include "hardware/soak.h"
#include "options.h"
#include "s3_url.h"
#include "session.h"
#include "util.h"

namespace verbs3 {
namespace {

bool Test(int argc, char** argv) {
  if (argc != 3 && argc != 4) {
    throw Error("usage: soak_test s3://bucket/prefix/ <seconds> [nics]");
  }
  const S3Url parent = ParseTestPrefix(argv[1]);
  SoakSettings settings;
  settings.seconds = ParseSeconds(argv[2]);
  Options options;
  options.nics = argc == 4 ? argv[3] : "";
  const Session session(options);
  std::fputs(session.About().c_str(), stdout);
  return RunSoakTest(TargetOf(session, parent), settings);
}

}  // namespace
}  // namespace verbs3

int main(int argc, char** argv) {
  return verbs3::HardwareTestMain("soak_test",
                                  [&] { return verbs3::Test(argc, argv); });
}
