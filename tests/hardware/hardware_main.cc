// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "cancel.h"
#include "hardware/hardware_tests.h"
#include "util.h"

namespace verbs3 {

S3Url ParseTestPrefix(const std::string& url) {
  const S3Url parent = ParseS3Prefix(url);
  if (parent.key.empty()) {
    throw Error(
        "give a prefix that is meant for tests, such as "
        "s3://bucket/test/, and not a whole bucket: " +
        url);
  }
  return parent;
}

double ParseSeconds(const std::string& text) {
  char* end = nullptr;
  const double seconds = std::strtod(text.c_str(), &end);
  if (text.empty() || *end != '\0' || !std::isfinite(seconds) || seconds <= 0) {
    throw Error("'" + text + "' is not a number of seconds above 0");
  }
  return seconds;
}

EngineConfig MakeEngineConfig(const TestTarget& target, int threads,
                              int requests_per_thread, size_t request_size) {
  EngineConfig config;
  config.buffers = PlanBuffers({request_size, UINT64_MAX, threads,
                                requests_per_thread, target.nics.size()},
                               CurrentMemoryLimits());
  return config;
}

int HardwareTestMain(const char* name, const std::function<bool()>& test) {
  InstallSignalHandlers();  // so that Ctrl-C deletes the objects
  bool passed = false;
  try {
    passed = test() && !interrupted;
    std::puts(passed ? "ALL PASSED" : "FAILED");
  } catch (const std::exception& e) {
    std::fflush(stdout);
    std::fprintf(stderr, "%s: %s\n", name, e.what());
  }
  if (interrupted) {
    return 130;
  }
  return passed ? 0 : 1;
}

}  // namespace verbs3
