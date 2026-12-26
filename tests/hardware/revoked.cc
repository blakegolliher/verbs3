// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "hardware/revoked.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "answer.h"
#include "cancel.h"
#include "hardware/hardware_tests.h"
#include "hardware/owned_objects.h"
#include "nic.h"
#include "protocol.h"
#include "rdma.h"
#include "s3_config.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr size_t kTestObjectSize = 4 * kMib;
constexpr size_t kAlignment = 4096;
constexpr char kUntouched = 0x5a;
constexpr int kRounds = 5;

// The test through one NIC.
class RevokedTest {
 public:
  // The first two must outlive this. The path with this index decides which NIC
  // it is.
  RevokedTest(const TestTarget* target, OwnedObjects* owned, size_t path_index)
      : config_(*target->s3),
        rdma_(*target->rdma),
        owned_(*owned),
        path_index_(path_index) {}
  RevokedTest(const RevokedTest&) = delete;
  RevokedTest& operator=(const RevokedTest&) = delete;

  // Returns true if everything passed. Throws Error, or Interrupted.
  bool Run();

 private:
  // Releases what std::aligned_alloc() returned.
  struct Free {
    void operator()(char* memory) const { std::free(memory); }
  };

  // Returns memory that stays allocated until the end, so that no address is
  // used twice. Throws Error.
  char* NewBuffer();
  // Returns a token for the whole buffer. Throws Error.
  std::string TokenFor(RdmaBuffer& registration) const {
    return registration.Token(/*offset=*/0, kTestObjectSize,
                              config_.paths[path_index_].nic);
  }
  // Registers the buffer, and ends that again. Returns the key that it had.
  // Throws Error.
  uint32_t KeyOfNewRegistration(char* buffer);
  // Sends a request on a connection of its own, because a server may close one
  // after a transfer that failed. The next request on it would fail, too,
  // whatever the NIC does. Throws Error if the request can't be started.
  S3Response Send(Direction direction, const std::string& key,
                  const std::string& token) const;

  // Prints the result of a step, and counts it if it failed.
  void Check(bool passed, const char* step, const std::string& detail);

  // ---- The steps of Run(). All throw Error if they can't be done. ----

  // Uploads the object that every download asks for.
  void Upload(const std::string& token);
  // Prints whether the NIC gives the same key again.
  void PrintKeyReuse();
  // Lets the server use a token whose registration ended.
  void UseStaleToken(const std::string& stale, const char* old_buffer,
                     const char* new_buffer);
  // Downloads the object, whose data is `expected`.
  void CheckNextDownload(const std::string& token, const char* buffer,
                         const char* expected);

  const S3Config& config_;
  Rdma& rdma_;
  OwnedObjects& owned_;
  const size_t path_index_;
  // The key of the object that every download asks for.
  std::string object_;
  std::vector<std::unique_ptr<char, Free>> memory_;
  int failures_ = 0;
};

// Returns how much isn't as NewBuffer() left it, or an empty string.
std::string Changes(const char* buffer) {
  const auto unchanged =
      std::count(buffer, buffer + kTestObjectSize, kUntouched);
  const size_t changed = kTestObjectSize - static_cast<size_t>(unchanged);
  return changed > 0 ? std::to_string(changed) + " bytes changed" : "";
}

// Returns true if the server used the token. Its RDMA operation failed then,
// and it says so, or it claims success, see src/arrival.h. Any other answer
// would be the same with a good token, so it proves nothing.
bool TriedRdma(const S3Response& response) {
  const RdmaReply reply = ClassifyReply(response.Header(kRdmaReplyHeader));
  return response.status == 500 ||
         (response.HasSuccessStatus() &&
          (reply == RdmaReply::kMoved || reply == RdmaReply::kFailed));
}

std::string Describe(const S3Response& response, double seconds) {
  std::string text =
      StrFormat("HTTP %d, x-amz-rdma-reply '%s' (%.3f s)", response.status,
                response.Header(kRdmaReplyHeader).c_str(), seconds);
  if (!response.HasSuccessStatus()) {
    text += " - " + response.ErrorText();
  }
  return text;
}

bool RevokedTest::Run() {
  char* const data = NewBuffer();
  FillRandom(data, kTestObjectSize);
  const std::unique_ptr<RdmaBuffer> data_registration =
      rdma_.RegisterBuffer(data, kTestObjectSize);
  Upload(TokenFor(*data_registration));
  PrintKeyReuse();

  char* old_buffer = NewBuffer();
  std::unique_ptr<RdmaBuffer> old_registration =
      rdma_.RegisterBuffer(old_buffer, kTestObjectSize);
  for (int round = 1; round <= kRounds; ++round) {
    ThrowIfInterrupted();
    std::printf("round %d\n", round);
    const std::string stale = TokenFor(*old_registration);
    char* const new_buffer = NewBuffer();
    std::unique_ptr<RdmaBuffer> new_registration =
        rdma_.RegisterBuffer(new_buffer, kTestObjectSize);
    old_registration.reset();
    UseStaleToken(stale, old_buffer, new_buffer);
    CheckNextDownload(TokenFor(*new_registration), new_buffer, data);
    std::memset(new_buffer, kUntouched, kTestObjectSize);
    old_buffer = new_buffer;
    old_registration = std::move(new_registration);
  }
  return failures_ == 0;
}

char* RevokedTest::NewBuffer() {
  memory_.emplace_back(
      static_cast<char*>(std::aligned_alloc(kAlignment, kTestObjectSize)));
  char* const buffer = memory_.back().get();
  if (buffer == nullptr) {
    throw Error("no memory for another buffer");
  }
  std::memset(buffer, kUntouched, kTestObjectSize);
  return buffer;
}

uint32_t RevokedTest::KeyOfNewRegistration(char* buffer) {
  const std::unique_ptr<RdmaBuffer> registration =
      rdma_.RegisterBuffer(buffer, kTestObjectSize);
  return ParseToken(TokenFor(*registration)).value().rkey;
}

S3Response RevokedTest::Send(Direction direction, const std::string& key,
                             const std::string& token) const {
  S3Request request;
  request.method = direction == Direction::kUpload ? "PUT" : "GET";
  request.bucket = owned_.bucket();
  request.key = key;
  request.payload = RdmaTransfer{token, kTestObjectSize};
  return S3Connection(&config_, path_index_).Run(request);
}

void RevokedTest::Check(bool passed, const char* step,
                        const std::string& detail) {
  std::printf("  %s  %s %s\n", passed ? "ok  " : "FAIL", step, detail.c_str());
  if (!passed) {
    ++failures_;
  }
}

void RevokedTest::Upload(const std::string& token) {
  object_ = owned_.Claim("object");
  const S3Response response = Send(Direction::kUpload, object_, token);
  const std::string problem =
      RdmaProblem(response, Direction::kUpload, kTestObjectSize);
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
  const S3Response download = Send(Direction::kDownload, object_, stale);
  Check(TriedRdma(download), "the server tried to download with it:",
        Describe(download, Now() - start));
  const std::string old_changes = Changes(old_buffer);
  Check(old_changes.empty(), "the old buffer is untouched", old_changes);
  const std::string new_changes = Changes(new_buffer);
  Check(new_changes.empty(), "the new buffer is untouched", new_changes);

  start = Now();
  const S3Response upload =
      Send(Direction::kUpload, owned_.Claim("failed-upload"), stale);
  const bool has_failed =
      !RdmaProblem(upload, Direction::kUpload, kTestObjectSize).empty();
  Check(TriedRdma(upload) && has_failed,
        "the server tried to upload with it, and failed:",
        Describe(upload, Now() - start));
}

void RevokedTest::CheckNextDownload(const std::string& token,
                                    const char* buffer, const char* expected) {
  const double start = Now();
  const S3Response response = Send(Direction::kDownload, object_, token);
  const double seconds = Now() - start;
  std::string problem =
      RdmaProblem(response, Direction::kDownload, kTestObjectSize);
  if (problem.empty() && std::memcmp(expected, buffer, kTestObjectSize) != 0) {
    problem = "WRONG DATA";
  }
  Check(problem.empty(), "the next download works",
        StrFormat("%s (%.3f s)", problem.c_str(), seconds));
}

// Returns the index of the first path through each NIC.
std::vector<size_t> OnePathPerNic(const S3Config& config) {
  std::vector<size_t> indexes;
  std::set<size_t> nics;
  for (size_t i = 0; i < config.paths.size(); ++i) {
    if (nics.insert(config.paths[i].nic).second) {
      indexes.push_back(i);
    }
  }
  return indexes;
}

}  // namespace

bool RunRevokedTest(const TestTarget& target) {
  OwnedObjects owned(target.s3, target.parent, "revoked");
  return RunAndDelete(owned, [&] {
    bool has_passed = true;
    for (const size_t path_index : OnePathPerNic(*target.s3)) {
      const Nic& nic = target.nics->at(target.s3->paths[path_index].nic);
      std::printf("NIC %s, %s\n", nic.ibdev.c_str(), nic.ipv4.c_str());
      has_passed = RevokedTest(&target, &owned, path_index).Run() && has_passed;
    }
    return has_passed;
  });
}

}  // namespace verbs3
