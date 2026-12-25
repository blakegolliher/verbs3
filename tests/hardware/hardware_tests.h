// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the tests have in common that need an RDMA NIC and an object store to
// prove anything about RDMA. Their logic also runs offline, in
// tests/hardware_model_test.cc, against a fake store and a fake NIC: that shows
// what they do to a bucket.
#ifndef VERBS3_TESTS_HARDWARE_HARDWARE_TESTS_H_
#define VERBS3_TESTS_HARDWARE_HARDWARE_TESTS_H_

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include "engine.h"
#include "hardware/owned_objects.h"
#include "nic.h"
#include "rdma.h"
#include "s3_config.h"
#include "s3_url.h"
#include "session.h"

namespace verbs3 {

// Where a test runs. It doesn't own what the pointers lead to.
struct TestTarget {
  const S3Config* s3 = nullptr;
  const std::vector<Nic>* nics = nullptr;
  Rdma* rdma = nullptr;
  // Every run creates a prefix of its own below this.
  S3Url parent;
};

// Returns a configuration with buffers for exactly this many requests. The test
// registers each buffer `registrations` times with every NIC, which counts like
// that many NICs. Throws Error if that doesn't fit into memory.
EngineConfig MakeEngineConfig(const TestTarget& target, int threads,
                              int requests_per_thread, size_t request_size,
                              size_t registrations);

// Runs `test`, which returns true if it passed. Then deletes its objects, even
// if it threw an exception, which this prints. Returns true if the test passed
// and nothing is left.
bool RunAndDelete(OwnedObjects& owned, const std::function<bool()>& test);

// Reads a URL such as s3://bucket/prefix/. Throws Error if a test should not
// write there.
S3Url ParseTestPrefix(const std::string& url);

// Reads a number of seconds. Throws Error unless it is finite and above 0.
double ParseSeconds(const std::string& text);

// Returns the target for a test program with this session, which must outlive
// it.
TestTarget TargetOf(const Session& session, const S3Url& parent);

// Runs `test`, which returns true if it passed, and prints the verdict. Returns
// the exit code, which is kInterruptedExitCode after Ctrl-C.
int HardwareTestMain(const char* name, const std::function<bool()>& test);

}  // namespace verbs3

#endif  // VERBS3_TESTS_HARDWARE_HARDWARE_TESTS_H_
