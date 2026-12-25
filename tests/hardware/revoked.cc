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
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cancel.h"
#include "hardware/hardware_tests.h"
#include "hardware/owned_objects.h"
#include "protocol.h"
#include "rdma.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "util.h"

namespace verbs3 {

namespace {

constexpr size_t kSize = size_t{4} << 20;
constexpr size_t kAlignment = 4096;
constexpr char kUntouched = 0x5a;
constexpr int kRounds = 5;

class RevokedTest {
 public:
  // Both must outlive this.
  RevokedTest(const TestTarget* target, OwnedObjects* owned)
      : config_(*target->s3),
        rdma_(*target->rdma),
        owned_(*owned),
        nic_(config_.paths.front().nic) {}

  // Returns whether everything passed.
  bool Run();

 private:
  struct Free {
    void operator()(char* memory) const { std::free(memory); }
  };

  // Returns memory that stays allocated until the end, so that no address is
  // used twice.
  char* NewBuffer();
  std::string TokenFor(RdmaBuffer& registration) const {
    return registration.Token(/*offset=*/0, kSize, nic_);
  }
  uint32_t KeyOfNewRegistration(char* buffer);
  // Sends a request on a connection of its own, because a server may close one
  // after a transfer that failed. The next request on it would fail, too,
  // whatever the NIC does.
  S3Response Send(Transfer direction, const std::string& key,
                  const std::string& token) const;

  // Prints the result of a step, and counts it if it failed.
  void Check(bool passed, const char* step, const std::string& detail);
  void Upload(const std::string& token);
  void PrintKeyReuse();
  // Lets the server use a token whose registration ended.
  void UseStaleToken(const std::string& stale, const char* old_buffer,
                     const char* new_buffer);
  void CheckNextDownload(const std::string& token, const char* buffer,
                         const char* expected);

  const S3Config& config_;
  Rdma& rdma_;
  OwnedObjects& owned_;
  const size_t nic_;
  // The key of the object that every download asks for.
  std::string object_;
  std::vector<std::unique_ptr<char, Free>> memory_;
  int failures_ = 0;
};

// Returns how much isn't as NewBuffer() left it, or an empty string.
std::string Changes(const char* buffer) {
  const auto unchanged = std::count(buffer, buffer + kSize, kUntouched);
  const size_t changed = kSize - static_cast<size_t>(unchanged);
  return changed > 0 ? std::to_string(changed) + " bytes changed" : "";
}

// Returns whether the server used the token. Its RDMA operation failed then,
// and it says so, or it claims success, see src/arrival.h. Any other answer
// would be the same with a good token, so it proves nothing.
bool TriedRdma(const S3Response& response) {
  const RdmaReply reply = ClassifyReply(response.Header("x-amz-rdma-reply"));
  return response.status == 500 ||
         (response.HttpSucceeded() &&
          (reply == RdmaReply::kMoved || reply == RdmaReply::kFailed));
}

std::string Describe(const S3Response& response, double seconds) {
  std::string text =
      StrFormat("HTTP %d, x-amz-rdma-reply '%s' (%.3f s)", response.status,
                response.Header("x-amz-rdma-reply").c_str(), seconds);
  if (!response.HttpSucceeded()) {
    text += " - " + response.ErrorText();
  }
  return text;
}

bool RevokedTest::Run() {
  char* const data = NewBuffer();
  FillRandom(data, kSize);
  const std::unique_ptr<RdmaBuffer> data_registration =
      rdma_.RegisterBuffer(data, kSize);
  Upload(TokenFor(*data_registration));
  PrintKeyReuse();

  char* old_buffer = NewBuffer();
  std::unique_ptr<RdmaBuffer> old_registration =
      rdma_.RegisterBuffer(old_buffer, kSize);
  for (int round = 1; round <= kRounds; ++round) {
    ThrowIfInterrupted();
    std::printf("round %d\n", round);
    const std::string stale = TokenFor(*old_registration);
    char* const new_buffer = NewBuffer();
    std::unique_ptr<RdmaBuffer> new_registration =
        rdma_.RegisterBuffer(new_buffer, kSize);
    old_registration.reset();
    UseStaleToken(stale, old_buffer, new_buffer);
    CheckNextDownload(TokenFor(*new_registration), new_buffer, data);
    std::memset(new_buffer, kUntouched, kSize);
    old_buffer = new_buffer;
    old_registration = std::move(new_registration);
  }
  return failures_ == 0;
}

char* RevokedTest::NewBuffer() {
  memory_.emplace_back(
      static_cast<char*>(std::aligned_alloc(kAlignment, kSize)));
  char* const buffer = memory_.back().get();
  if (buffer == nullptr) {
    throw Error("no memory for another buffer");
  }
  std::memset(buffer, kUntouched, kSize);
  return buffer;
}

uint32_t RevokedTest::KeyOfNewRegistration(char* buffer) {
  const std::unique_ptr<RdmaBuffer> registration =
      rdma_.RegisterBuffer(buffer, kSize);
  return ParseToken(TokenFor(*registration)).value().rkey;
}

S3Response RevokedTest::Send(Transfer direction, const std::string& key,
                             const std::string& token) const {
  S3Request request;
  request.method = direction == Transfer::kUpload ? "PUT" : "GET";
  request.bucket = owned_.bucket();
  request.key = key;
  request.payload = RdmaTransfer{token, kSize};
  return S3Connection(&config_, 0).Run(request);
}

void RevokedTest::Check(bool passed, const char* step,
                        const std::string& detail) {
  std::printf("  %s  %s %s\n", passed ? "ok  " : "FAIL", step, detail.c_str());
  failures_ += passed ? 0 : 1;
}

void RevokedTest::Upload(const std::string& token) {
  object_ = owned_.Claim("object");
  const S3Response response = Send(Transfer::kUpload, object_, token);
  const std::string problem = RdmaProblem(response, Transfer::kUpload, kSize);
  Check(problem.empty(), "upload", problem);
}

void RevokedTest::PrintKeyReuse() {
  char* const buffer = NewBuffer();
  const uint32_t first = KeyOfNewRegistration(buffer);
  const uint32_t second = KeyOfNewRegistration(buffer);
  std::printf(
      "  note  registering the same memory twice gave the keys 0x%x, 0x%x\n",
      first, second);
}

void RevokedTest::UseStaleToken(const std::string& stale,
                                const char* old_buffer,
                                const char* new_buffer) {
  double start = Now();
  const S3Response download = Send(Transfer::kDownload, object_, stale);
  Check(TriedRdma(download), "the server tried to download with it:",
        Describe(download, Now() - start));
  const std::string old_changes = Changes(old_buffer);
  Check(old_changes.empty(), "the old buffer is untouched", old_changes);
  const std::string new_changes = Changes(new_buffer);
  Check(new_changes.empty(), "the new buffer is untouched", new_changes);

  start = Now();
  const S3Response upload =
      Send(Transfer::kUpload, owned_.Claim("failed-upload"), stale);
  const bool has_failed =
      !RdmaProblem(upload, Transfer::kUpload, kSize).empty();
  Check(TriedRdma(upload) && has_failed,
        "the server tried to upload with it, and failed:",
        Describe(upload, Now() - start));
}

void RevokedTest::CheckNextDownload(const std::string& token,
                                    const char* buffer, const char* expected) {
  const double start = Now();
  const S3Response response = Send(Transfer::kDownload, object_, token);
  const double seconds = Now() - start;
  const std::string problem = RdmaProblem(response, Transfer::kDownload, kSize);
  const bool is_same = std::memcmp(expected, buffer, kSize) == 0;
  Check(problem.empty() && is_same, "the next download works",
        problem + StrFormat(" (%.3f s)", seconds));
}

}  // namespace

bool RunRevokedTest(const TestTarget& target) {
  OwnedObjects owned(target.s3, target.parent, "revoked");
  bool has_passed = false;
  try {
    has_passed = RevokedTest(&target, &owned).Run();
  } catch (const Error& e) {
    std::printf("  FAIL  %s\n", e.what());
  }
  return owned.DeleteAll() && has_passed;
}

}  // namespace verbs3
