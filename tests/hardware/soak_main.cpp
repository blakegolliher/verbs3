// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
//   soak_test s3://bucket/prefix/ <seconds> [nics]
#include <cstdio>

#include "engine.h"
#include "hardware/hardware_tests.h"
#include "session.h"
#include "util.h"

int main(int argc, char** argv) {
  return verbs3::HardwareTestMain("soak_test", [&] {
    if (argc != 3 && argc != 4) {
      throw Error("usage: soak_test s3://bucket/prefix/ <seconds> [nics]");
    }
    const S3Url parent = verbs3::ParseTestPrefix(argv[1]);
    verbs3::SoakSettings settings;
    settings.seconds = verbs3::ParseSeconds(argv[2]);
    Options options;
    options.nics = argc == 4 ? argv[3] : "";
    installSignalHandlers();
    const Session session(options, true);
    std::fputs(session.about().c_str(), stdout);
    return verbs3::RunSoakTest(
        {session.s3, session.nics, *session.rdma, parent}, settings);
  });
}
