// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Tests that need an RDMA NIC and an object store to prove anything about
// RDMA. Their logic also runs offline, in tests/hardware_model_test.cc,
// against a fake store and a fake NIC: that shows what they do to a bucket.
#ifndef VERBS3_TESTS_HARDWARE_HARDWARE_TESTS_H_
#define VERBS3_TESTS_HARDWARE_HARDWARE_TESTS_H_

#include <functional>
#include <string>
#include <vector>

#include "engine.h"
#include "nic.h"
#include "rdma.h"
#include "s3.h"
#include "s3_url.h"

namespace verbs3 {

struct TestTarget {
  const S3Config& s3;
  const std::vector<Nic>& nics;
  Rdma& rdma;
  S3Url parent;  // every run creates its own prefix below it
};

struct SoakSettings {
  double seconds = 0;
  int threads = 8;
  int requests_per_thread = 16;
  size_t largest_object = 16 << 20;
};

struct FaultsSettings {
  int threads = 4;
  int requests_per_thread = 8;
  size_t objects = 400;
  size_t object_size = 3 << 20;
};

// All print what they do and return whether everything passed.
bool RunSoakTest(const TestTarget& target, const SoakSettings& settings);
bool RunFaultsTest(const TestTarget& target, const FaultsSettings& settings);
bool RunRevokedTest(const TestTarget& target);

// Buffers for exactly this many requests, or Error if they don't fit into
// memory
EngineConfig MakeEngineConfig(const TestTarget& target, int threads,
                              int requests_per_thread, size_t request_size);

// Both throw Error for anything that a test should not start with.
S3Url ParseTestPrefix(const std::string& url);  // s3://bucket/prefix/
double ParseSeconds(const std::string& text);   // finite and above 0

// Runs `test`, prints the verdict and returns the exit code, which is 130 after
// Ctrl-C.
int HardwareTestMain(const char* name, const std::function<bool()>& test);

}  // namespace verbs3

#endif  // VERBS3_TESTS_HARDWARE_HARDWARE_TESTS_H_
