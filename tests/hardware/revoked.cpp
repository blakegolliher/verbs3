// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What happens when the server uses a token after its buffer was deregistered?
// That is what a server does that is still busy with a request we gave up on.
// The memory must stay untouched, and other requests on the same NIC must go on
// working.
//
// Deregistering alone doesn't achieve that: registering the same memory again
// usually gets the same key, and then the old token is valid again. So the
// engine moves to a new address, registers that first, and never uses the old
// address again. This test does the same.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "hardware/hardware_tests.h"
#include "hardware/owned_objects.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr size_t kSize = 4 << 20;
constexpr char kUntouched = 0x5a;
constexpr int kRounds = 5;

class RevokedTest {
 public:
  RevokedTest(const TestTarget& target, OwnedObjects& owned)
      : rdma_(target.rdma),
        connection_(target.s3, 0),
        nic_(connection_.path().nic),
        bucket_(owned.bucket()),
        object_(owned.Claim("object")),
        failed_upload_(owned.Claim("failed-upload")) {}

  bool Run() {
    char* data = NewBuffer();
    fillRandom(data, kSize);
    const auto data_registration = rdma_.registerBuffer(data, kSize);
    const std::string upload_token = data_registration->token(0, kSize, nic_);
    const std::string problem =
        rdmaProblem(Send("PUT", object_, upload_token), true, kSize);
    Check(problem.empty(), "upload", problem);
    PrintKeyReuse();

    char* old = NewBuffer();
    auto old_registration = rdma_.registerBuffer(old, kSize);
    for (int round = 1; round <= kRounds; ++round) {
      std::printf("round %d\n", round);
      const std::string stale = old_registration->token(0, kSize, nic_);
      char* fresh = NewBuffer();
      auto fresh_registration = rdma_.registerBuffer(fresh, kSize);
      old_registration.reset();
      UseStaleToken(stale, old, fresh);
      CheckNextDownload(fresh_registration->token(0, kSize, nic_), fresh, data);
      std::memset(fresh, kUntouched, kSize);
      old = fresh;
      old_registration = std::move(fresh_registration);
    }
    return failures_ == 0;
  }

 private:
  using Memory = std::unique_ptr<char, decltype(&std::free)>;

  // All buffers stay allocated until the end, so that no address is used twice.
  char* NewBuffer() {
    memory_.emplace_back(static_cast<char*>(std::aligned_alloc(4096, kSize)),
                         std::free);
    std::memset(memory_.back().get(), kUntouched, kSize);
    return memory_.back().get();
  }

  static std::string Changes(const char* buffer) {
    size_t changed = 0;
    for (size_t i = 0; i < kSize; ++i) {
      changed += buffer[i] != kUntouched;
    }
    return changed > 0 ? std::to_string(changed) + " bytes changed" : "";
  }

  void Check(bool ok, const char* what, const std::string& detail) {
    std::printf("  %s  %s %s\n", ok ? "ok  " : "FAIL", what, detail.c_str());
    failures_ += ok ? 0 : 1;
  }

  S3Response Send(const char* method, const std::string& key,
                  const std::string& token) {
    S3Request request;
    request.method = method;
    request.bucket = bucket_;
    request.key = key;
    request.rdmaToken = token.c_str();
    request.payloadLen = kSize;
    return connection_.run(request);
  }

  void PrintKeyReuse() {
    char* buffer = NewBuffer();
    TokenInfo first;
    TokenInfo second;
    decodeToken(rdma_.registerBuffer(buffer, kSize)->token(0, kSize, nic_),
                first);
    decodeToken(rdma_.registerBuffer(buffer, kSize)->token(0, kSize, nic_),
                second);
    std::printf(
        "  note  registering the same memory twice gave the keys 0x%x, 0x%x\n",
        first.rkey, second.rkey);
  }

  void UseStaleToken(const std::string& stale, const char* old,
                     const char* fresh) {
    const double start = now();
    const S3Response response = Send("GET", object_, stale);
    // The server may claim success here, see src/arrival.h.
    std::printf("  note  download with a revoked token: HTTP %ld, "
                "x-amz-rdma-reply %s (%.3f s)\n",
                response.status, response.header("x-amz-rdma-reply").c_str(),
                now() - start);
    Check(Changes(old).empty(), "the old buffer is untouched", Changes(old));
    Check(Changes(fresh).empty(), "the new buffer is untouched",
          Changes(fresh));
    const std::string problem =
        rdmaProblem(Send("PUT", failed_upload_, stale), true, kSize);
    Check(!problem.empty(), "upload with a revoked token fails:", problem);
  }

  void CheckNextDownload(const std::string& token, const char* buffer,
                         const char* want) {
    const double start = now();
    const std::string problem =
        rdmaProblem(Send("GET", object_, token), false, kSize);
    Check(problem.empty() && std::memcmp(want, buffer, kSize) == 0,
          "the next download works",
          problem + strf(" (%.3f s)", now() - start));
  }

  Rdma& rdma_;
  S3Conn connection_;
  const size_t nic_;
  const std::string bucket_;
  const std::string object_;
  const std::string failed_upload_;
  std::vector<Memory> memory_;
  int failures_ = 0;
};

}  // namespace

bool RunRevokedTest(const TestTarget& target) {
  OwnedObjects owned(target.parent, "revoked");
  bool ok = false;
  try {
    ok = RevokedTest(target, owned).Run();
  } catch (const Error& e) {
    std::printf("  FAIL  %s\n", e.what());
  }
  return owned.DeleteAll(target.s3) && ok;
}

}  // namespace verbs3
