// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "hardware/hardware_tests.h"

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <string>

#include "cancel.h"
#include "engine.h"
#include "exit_code.h"
#include "hardware/owned_objects.h"
#include "memory_limits.h"
#include "plan.h"
#include "s3_url.h"
#include "session.h"
#include "util.h"

namespace verbs3 {
namespace {

// Deleting some hundred objects takes much less, unless the server is gone.
constexpr double kCleanupSeconds = 300;

}  // namespace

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
                              int requests_per_thread, size_t request_size,
                              size_t registrations) {
  BufferDemand demand;
  demand.request_size = request_size;
  demand.threads = threads;
  demand.concurrency = requests_per_thread;
  demand.registrations = target.nics->size() * registrations;
  EngineConfig config;
  config.buffer_plan = PlanBuffers(demand, CurrentMemoryLimits());
  return config;
}

bool RunAndDelete(OwnedObjects& owned, const std::function<bool()>& test) {
  bool has_passed = false;
  try {
    has_passed = test();
  } catch (const std::exception& e) {
    std::printf("  FAIL  %s\n", e.what());
  }
  return owned.DeleteAll(kCleanupSeconds) && has_passed;
}

TestTarget TargetOf(const Session& session, const S3Url& parent) {
  TestTarget target;
  target.s3 = &session.s3();
  target.nics = &session.nics();
  target.rdma = session.rdma();
  target.parent = parent;
  return target;
}

int HardwareTestMain(const char* name, const std::function<bool()>& test) {
  InstallSignalHandlers();  // So that Ctrl-C deletes the objects.
  bool has_passed = false;
  try {
    has_passed = test() && !interrupted;
  } catch (const std::exception& e) {
    std::fflush(stdout);
    std::fprintf(stderr, "%s: %s\n", name, e.what());
  }
  std::puts(has_passed ? "ALL PASSED" : "FAILED");
  if (interrupted) {
    return kInterruptedExitCode;
  }
  return has_passed ? 0 : kFailureExitCode;
}

}  // namespace verbs3
