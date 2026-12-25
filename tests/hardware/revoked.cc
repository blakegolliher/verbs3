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

#include "cancel.h"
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
      : config_(target.s3),
        rdma_(target.rdma),
        owned_(owned),
        nic_(target.s3.paths.at(0).nic) {}

  bool Run() {
    char* data = NewBuffer();
    FillRandom(data, kSize);
    const auto data_registration = rdma_.RegisterBuffer(data, kSize);
    const std::string upload_token = data_registration->Token(0, kSize, nic_);
    object_ = owned_.Claim("object");
    const std::string problem =
        RdmaProblem(Send("PUT", object_, upload_token), true, kSize);
    Check(problem.empty(), "upload", problem);
    PrintKeyReuse();

    char* old = NewBuffer();
    auto old_registration = rdma_.RegisterBuffer(old, kSize);
    for (int round = 1; round <= kRounds; ++round) {
      ThrowIfInterrupted();
      std::printf("round %d\n", round);
      const std::string stale = old_registration->Token(0, kSize, nic_);
      char* fresh = NewBuffer();
      auto fresh_registration = rdma_.RegisterBuffer(fresh, kSize);
      old_registration.reset();
      UseStaleToken(stale, old, fresh);
      CheckNextDownload(fresh_registration->Token(0, kSize, nic_), fresh, data);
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

  // Every request has its own connection, because a server may close one after
  // a transfer that failed. The next request on it would fail too, whatever the
  // NIC does.
  S3Response Send(const char* method, const std::string& key,
                  const std::string& token) {
    S3Request request;
    request.method = method;
    request.bucket = owned_.bucket();
    request.key = key;
    request.payload = RdmaTransfer{token, kSize};
    return S3Conn(config_, 0).Run(request);
  }

  void PrintKeyReuse() {
    char* buffer = NewBuffer();
    TokenInfo first;
    TokenInfo second;
    DecodeToken(rdma_.RegisterBuffer(buffer, kSize)->Token(0, kSize, nic_),
                first);
    DecodeToken(rdma_.RegisterBuffer(buffer, kSize)->Token(0, kSize, nic_),
                second);
    std::printf(
        "  note  registering the same memory twice gave the keys 0x%x, 0x%x\n",
        first.rkey, second.rkey);
  }

  // Did the server use the token? Its RDMA operation failed then, and it says
  // so, or it claims success, see src/arrival.h. Any other answer would be the
  // same with a good token, so it proves nothing.
  static bool TriedRdma(const S3Response& response) {
    const RdmaReply reply = ClassifyReply(response.Header("x-amz-rdma-reply"));
    return response.status == 500 ||
           (response.HttpSucceeded() &&
            (reply == RdmaReply::kMoved || reply == RdmaReply::kFailed));
  }

  static std::string Describe(const S3Response& response, double seconds) {
    return StrFormat(
        "HTTP %ld, x-amz-rdma-reply '%s' (%.3f s) %s", response.status,
        response.Header("x-amz-rdma-reply").c_str(), seconds,
        response.HttpSucceeded() ? "" : ("- " + response.ErrorText()).c_str());
  }

  void UseStaleToken(const std::string& stale, const char* old,
                     const char* fresh) {
    double start = Now();
    const S3Response download = Send("GET", object_, stale);
    Check(TriedRdma(download), "the server tried to download with it:",
          Describe(download, Now() - start));
    Check(Changes(old).empty(), "the old buffer is untouched", Changes(old));
    Check(Changes(fresh).empty(), "the new buffer is untouched",
          Changes(fresh));
    start = Now();
    const S3Response upload = Send("PUT", owned_.Claim("failed-upload"), stale);
    Check(TriedRdma(upload) && !RdmaProblem(upload, true, kSize).empty(),
          "the server tried to upload with it, and failed:",
          Describe(upload, Now() - start));
  }

  void CheckNextDownload(const std::string& token, const char* buffer,
                         const char* want) {
    const double start = Now();
    const std::string problem =
        RdmaProblem(Send("GET", object_, token), false, kSize);
    Check(problem.empty() && std::memcmp(want, buffer, kSize) == 0,
          "the next download works",
          problem + StrFormat(" (%.3f s)", Now() - start));
  }

  const S3Config& config_;
  Rdma& rdma_;
  OwnedObjects& owned_;
  const size_t nic_;
  std::string object_;  // its key, empty before the upload
  std::vector<Memory> memory_;
  int failures_ = 0;
};

}  // namespace

bool RunRevokedTest(const TestTarget& target) {
  OwnedObjects owned(target.s3, target.parent, "revoked");
  bool ok = false;
  try {
    ok = RevokedTest(target, owned).Run();
  } catch (const Error& e) {
    std::printf("  FAIL  %s\n", e.what());
  }
  return owned.DeleteAll() && ok;
}

}  // namespace verbs3
