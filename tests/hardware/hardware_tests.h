// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Tests that need an RDMA NIC and an object store to prove anything about
// RDMA. Their logic also runs offline, in tests/hardware_model_test.cc,
// against a fake store and a fake NIC: that shows what they do to a bucket.
#ifndef VERBS3_TESTS_HARDWARE_HARDWARE_TESTS_H_
#define VERBS3_TESTS_HARDWARE_HARDWARE_TESTS_H_

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include "engine.h"
#include "nic.h"
#include "rdma.h"
#include "s3_config.h"
#include "s3_url.h"
#include "session.h"

namespace verbs3 {

struct TestTarget {
  const S3Config* s3 = nullptr;
  const std::vector<Nic>* nics = nullptr;
  Rdma* rdma = nullptr;
  // Every run creates a prefix of its own below this.
  S3Url parent;
};

struct SoakSettings {
  double seconds = 0;
  int threads = 8;
  int requests_per_thread = 16;
  size_t largest_object = size_t{16} << 20;
};

struct FaultsSettings {
  int threads = 4;
  int requests_per_thread = 8;
  size_t objects = 400;
  size_t object_size = size_t{3} << 20;
};

// All print what they do and return whether everything passed.
bool RunSoakTest(const TestTarget& target, const SoakSettings& settings);
bool RunFaultsTest(const TestTarget& target, const FaultsSettings& settings);
bool RunRevokedTest(const TestTarget& target);

// Returns a configuration with buffers for exactly this many requests. Throws
// Error if they don't fit into memory.
EngineConfig MakeEngineConfig(const TestTarget& target, int threads,
                              int requests_per_thread, size_t request_size);

// Reads a URL such as s3://bucket/prefix/. Throws Error if a test should not
// write there.
S3Url ParseTestPrefix(const std::string& url);
// Reads a number of seconds. Throws Error unless it is finite and above 0.
double ParseSeconds(const std::string& text);

// Returns the target for a test program with this session, which must outlive
// it.
TestTarget TargetOf(const Session& session, const S3Url& parent);

// Runs `test`, prints the verdict and returns the exit code, which is 130 after
// Ctrl-C.
int HardwareTestMain(const char* name, const std::function<bool()>& test);

}  // namespace verbs3

#endif  // VERBS3_TESTS_HARDWARE_HARDWARE_TESTS_H_
