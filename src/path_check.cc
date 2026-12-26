// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "path_check.h"

#include <algorithm>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "answer.h"
#include "buffer.h"
#include "cancel.h"
#include "control_request.h"
#include "counters.h"
#include "nic.h"
#include "protocol.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "s3_operations.h"
#include "scratch.h"
#include "util.h"

namespace verbs3 {
namespace {

// The size of the test object.
constexpr size_t kTestObjectSize = kMib;

// What a buffer has in it before a download.
constexpr char kPattern = '\xa5';

// Returns true if the server refused a request only because it has too many.
bool IsBusy(const S3Response& response) {
  return response.status == kHttpTooManyRequests ||
         response.status == kHttpServiceUnavailable;
}

// How long deleting the test object may take.
constexpr double kDeleteSeconds = 30;

const char* MethodOf(Direction direction) {
  return direction == Direction::kUpload ? "PUT" : "GET";
}

// Returns what is wrong with a download of kTestObjectSize bytes, or an empty
// string.
std::string Compare(const char* received, const char* expected) {
  const char* const end = received + kTestObjectSize;
  const char* const difference = std::mismatch(received, end, expected).first;
  if (difference == end) {
    return "";
  }
  if (std::count(received, end, kPattern) == std::ptrdiff_t{kTestObjectSize}) {
    return "NO DATA ARRIVED: the server reported success but never wrote to "
           "our buffer. Check that client and server use the same RoCE MTU.";
  }
  return StrFormat("data differs from byte %td on", difference - received);
}

// One test. See CheckPath().
class PathCheck {
 public:
  // The target must outlive this. Throws Error.
  PathCheck(const CheckTarget* target, size_t path_index);
  PathCheck(const PathCheck&) = delete;
  PathCheck& operator=(const PathCheck&) = delete;

  // Does all steps, and deletes the object at the end. Call this only once.
  // Throws Error if there is no way to go on, or Interrupted.
  CheckResult Run();

 private:
  // ---- The steps. All but DeleteTestObject() throw what Run() throws. ----

  // Returns true if the server moved the data.
  bool UploadByRdma();
  // Checks that the server stored all bytes. One that ignored the token has
  // stored an empty object.
  void CheckStoredSize();
  // Checks what the server writes into our memory.
  void DownloadByRdma();
  // Checks what the server stored, without any RDMA.
  void DownloadByHttp();
  // Compares a download with what was uploaded. Returns true if it is the same.
  bool CheckData(const std::string& step, const char* received);
  // Deletes the test object, also after Ctrl-C. Returns false if it can still
  // be there.
  bool DeleteTestObject() noexcept;

  // ---- Requests ----

  // Moves the test object from or to a new buffer, and adds the step. Returns
  // the buffer if the server says that it did so, otherwise null. Throws Error
  // or Interrupted.
  std::unique_ptr<TransferBuffer> MoveByRdma(Direction direction);
  // Returns a buffer with what it needs before the request.
  std::unique_ptr<TransferBuffer> MakeBuffer(Direction direction) const;
  // Returns a request for the test object.
  S3Request RequestFor(const std::string& method, const Payload& payload) const;
  // These return the response, which can be a failure. They throw Error if
  // the request can't be started, or Interrupted. Send() sends it once, and the
  // other one until the answer is clear, but not too often. That one is only
  // for requests without RDMA, where asking again does no harm.
  S3Response Send(const S3Request& request);
  S3Response SendUntilClear(const S3Request& request);
  // Tells the user that this answer led to nothing, and waits a while.
  void WaitBeforeRetry(const S3Request& request, const S3Response& response,
                       int attempt);
  // Does the same as Send(), and notes what an upload means for the object.
  S3Response SendAndNote(const S3Request& request, Direction direction);
  // Checks that the NIC moved about kTestObjectSize bytes in this direction.
  void CheckCounters(Direction direction,
                     const std::vector<PortCounters>& before);

  // ---- What the user gets to see ----

  // These two print more with -v, and nothing without it.
  void LogToken(const std::string& token, Direction direction) const;
  void LogResponse(const S3Request& request, const S3Response& response) const;
  // Prints one line about a step.
  static void PrintStep(const char* verdict, const std::string& step,
                        const std::string& detail);
  // Prints the step and counts it if it failed.
  void AddStep(bool passed, const std::string& step, const std::string& detail);

  const CheckTarget& target_;
  S3Connection connection_;
  // Only the one that this path uses.
  const std::vector<Nic> nics_;
  std::string key_;
  std::vector<char> data_;

  // True if an upload was sent, so that the object may exist.
  bool maybe_stored_ = false;
  // True if nobody knows what became of the upload.
  bool is_unclear_ = false;
  // True if the server says that the object exists.
  bool is_stored_ = false;
  // The version that the upload created, or empty if the server named none.
  std::string version_;
  CheckResult result_;
};

PathCheck::PathCheck(const CheckTarget* target, size_t path_index)
    : target_(*target),
      connection_(target->s3, path_index),
      nics_{target->nics->at(connection_.path().nic)},
      data_(kTestObjectSize) {
  connection_.CancelOn(&interrupted);
  uint64_t name = 0;
  FillRandom(&name, sizeof(name));
  key_ = target_.parent.key + kCheckKeyStart + StrFormat("%016" PRIx64, name);
  FillRandom(data_.data(), data_.size());
}

CheckResult PathCheck::Run() {
  try {
    if (UploadByRdma()) {
      DownloadByRdma();
    }
    if (is_stored_) {
      DownloadByHttp();
    }
  } catch (...) {
    DeleteTestObject();
    throw;
  }
  result_.object_left = !DeleteTestObject();
  return result_;
}

// ---- The steps --------------------------------------------------------------

bool PathCheck::UploadByRdma() {
  const std::vector<PortCounters> before = ReadCounters(nics_, target_.sysfs);
  const bool has_moved = MoveByRdma(Direction::kUpload) != nullptr;
  if (has_moved) {
    CheckCounters(Direction::kUpload, before);
  }
  if (!is_stored_) {
    return false;
  }
  CheckStoredSize();
  return has_moved;
}

void PathCheck::CheckStoredSize() {
  const S3Response response = SendUntilClear(RequestFor("HEAD", NoPayload{}));
  const std::string problem = WholeObjectProblem(response);
  const std::string length = response.Header("content-length");
  AddStep(problem.empty() && length == std::to_string(kTestObjectSize),
          "HEAD shows the full size",
          problem.empty() ? length + " bytes" : problem);
}

void PathCheck::DownloadByRdma() {
  const std::vector<PortCounters> before = ReadCounters(nics_, target_.sysfs);
  std::unique_ptr<TransferBuffer> buffer = MoveByRdma(Direction::kDownload);
  if (!buffer) {
    return;
  }
  CheckCounters(Direction::kDownload, before);
  if (!CheckData("RDMA download matches", buffer->data())) {
    // The data may still be on its way.
    TransferBuffer::Retire(std::move(buffer));
  }
}

void PathCheck::DownloadByHttp() {
  const std::string step = "Plain HTTP download matches";
  std::vector<char> buffer(kTestObjectSize, kPattern);
  const S3Request request =
      RequestFor("GET", HttpDownload{buffer.data(), kTestObjectSize});
  const std::string problem = PayloadProblem(request, SendUntilClear(request));
  if (problem.empty()) {
    CheckData(step, buffer.data());
  } else {
    AddStep(/*passed=*/false, step, problem);
  }
}

bool PathCheck::CheckData(const std::string& step, const char* received) {
  const std::string difference = Compare(received, data_.data());
  const bool is_same = difference.empty();
  AddStep(is_same, step, is_same ? "all bytes identical" : difference);
  return is_same;
}

bool PathCheck::DeleteTestObject() noexcept {
  if (!maybe_stored_) {
    return true;
  }
  const std::string& bucket = target_.parent.bucket;
  std::string problem;
  try {
    // Another connection, which goes on after Ctrl-C.
    S3Connection connection(target_.s3, /*index=*/0);
    connection.CancelAt(Now() + kDeleteSeconds);
    problem = DeleteObject(connection, bucket, key_, version_);
    if (is_unclear_) {
      connection.Pause(kLateUploadSeconds);
      problem = DeleteObject(connection, bucket, key_, version_);
      std::printf(
          "  note  the upload got no clear answer. If the server still stores "
          "it later, the test object s3://%s/%s stays\n",
          bucket.c_str(), key_.c_str());
    }
  } catch (const std::exception& e) {
    problem = e.what();
  }
  if (!problem.empty()) {
    std::printf("  note  could not delete the test object s3://%s/%s: %s\n",
                bucket.c_str(), key_.c_str(), problem.c_str());
  }
  return problem.empty();
}

void PathCheck::CheckCounters(Direction direction,
                              const std::vector<PortCounters>& before) {
  const bool is_upload = direction == Direction::kUpload;
  const std::vector<PortChanges> changes =
      ChangesBetween(before, ReadCounters(nics_, target_.sysfs));
  const PortChanges& port = changes.front();  // There is only one NIC.
  const auto increase_of = [&](const char* name) {
    const auto found = port.increases.find(name);
    return found == port.increases.end() ? std::nullopt : found->second;
  };
  // When the server is on this very NIC, as in local tests, all data counts as
  // received only.
  const bool is_local = connection_.path().ip == nics_.front().ipv4;
  const char* const data_name =
      is_upload && !is_local ? "port_xmit_data" : "port_rcv_data";
  const char* const request_name =
      is_upload ? "rx_read_requests" : "rx_write_requests";
  const std::optional<uint64_t> bytes = increase_of(data_name);
  const std::optional<uint64_t> requests = increase_of(request_name);

  const std::string step =
      std::string("NIC counters for the ") + MethodOf(direction);
  if (!bytes || !requests) {
    PrintStep("n/a", step,
              std::string("this NIC doesn't tell: ") +
                  (bytes ? request_name : data_name));
    ++result_.unconfirmed;
    return;
  }
  AddStep(*bytes >= kTestObjectSize && *requests > 0, step,
          StrFormat("%s +%s, %s +%" PRIu64 "%s", data_name,
                    HumanBytes(*bytes).c_str(), request_name, *requests,
                    *bytes > 2 * kTestObjectSize
                        ? "  (includes other traffic on this port)"
                        : ""));
}

// ---- Requests ---------------------------------------------------------------

S3Request PathCheck::RequestFor(const std::string& method,
                                const Payload& payload) const {
  S3Request request = MakeRequest(method, target_.parent.bucket, key_);
  request.payload = payload;
  return request;
}

std::unique_ptr<TransferBuffer> PathCheck::MoveByRdma(Direction direction) {
  for (int attempt = 1;; ++attempt) {
    std::unique_ptr<TransferBuffer> buffer = MakeBuffer(direction);
    const std::string token =
        buffer->Token(kTestObjectSize, connection_.path().nic);
    LogToken(token, direction);
    const S3Request request =
        RequestFor(MethodOf(direction), RdmaTransfer{token, kTestObjectSize});
    S3Response response;
    std::string problem;
    try {
      response = SendAndNote(request, direction);
      problem = PayloadProblem(request, response);
    } catch (...) {
      TransferBuffer::Retire(std::move(buffer));
      throw;
    }
    // A server that is just busy says nothing about RDMA. Every other failure
    // counts: it is no proof if RDMA works only now and then.
    const bool can_help = IsBusy(response) && attempt < kMaxAttempts;
    // This comes first, because Retire() can fail, too.
    if (!can_help) {
      AddStep(problem.empty(), request.method + " 1 MiB over RDMA", problem);
    }
    if (problem.empty()) {
      return buffer;
    }
    // The server may still use it.
    TransferBuffer::Retire(std::move(buffer));
    if (!can_help) {
      return nullptr;
    }
    WaitBeforeRetry(request, response, attempt);
  }
}

std::unique_ptr<TransferBuffer> PathCheck::MakeBuffer(
    Direction direction) const {
  auto buffer = std::make_unique<TransferBuffer>(kHugePageSize, target_.rdma);
  if (direction == Direction::kUpload) {
    std::memcpy(buffer->data(), data_.data(), kTestObjectSize);
  } else {
    std::memset(buffer->data(), kPattern, kTestObjectSize);
  }
  return buffer;
}

S3Response PathCheck::SendAndNote(const S3Request& request,
                                  Direction direction) {
  if (direction == Direction::kDownload) {
    return Send(request);
  }
  // Both stay true if there is never an answer.
  maybe_stored_ = true;
  is_unclear_ = true;
  S3Response response = Send(request);
  const Answer answer = Classify(response);
  is_unclear_ = answer == Answer::kUnclear;
  is_stored_ = answer == Answer::kSuccess;
  version_ = CreatedVersion(response);
  return response;
}

S3Response PathCheck::Send(const S3Request& request) {
  S3Response response = connection_.Run(request);
  LogResponse(request, response);
  if (connection_.Cancelled() && !response.HttpSucceeded()) {
    throw Interrupted();
  }
  return response;
}

S3Response PathCheck::SendUntilClear(const S3Request& request) {
  for (int attempt = 1;; ++attempt) {
    S3Response response = Send(request);
    const Answer answer = Classify(response);
    const bool can_help =
        answer == Answer::kUnclear || answer == Answer::kTransientError;
    if (!can_help || attempt == kMaxAttempts) {
      return response;
    }
    WaitBeforeRetry(request, response, attempt);
  }
}

void PathCheck::WaitBeforeRetry(const S3Request& request,
                                const S3Response& response, int attempt) {
  PrintStep("note", request.method, AnswerProblem(response) + ": asking again");
  connection_.Pause(RetryDelay(attempt));
}

// ---- What the user gets to see ----------------------------------------------

void PathCheck::LogToken(const std::string& token, Direction direction) const {
  if (target_.s3->verbosity == 0) {
    return;
  }
  std::printf("        %s\n", DescribeToken(token).c_str());
  std::printf(
      "        the server is expected to issue RDMA %s (inferred from the "
      "protocol)\n",
      direction == Direction::kUpload ? "READ, pulling from our buffer"
                                      : "WRITE, pushing into our buffer");
}

void PathCheck::LogResponse(const S3Request& request,
                            const S3Response& response) const {
  if (target_.s3->verbosity > 1) {
    std::printf("\n%s%s%s\n", response.request_head.c_str(),
                response.response_head.c_str(), response.body.c_str());
  } else if (target_.s3->verbosity > 0) {
    std::printf(
        "        %s %s: HTTP %d from %s in %.2f ms, x-amz-rdma-reply='%s', "
        "x-amz-rdma-bytes-transferred='%s'\n",
        request.method.c_str(), request.key.c_str(), response.status,
        response.server_ip.c_str(), response.seconds * 1000,
        response.Header(kRdmaReplyHeader).c_str(),
        response.Header(kRdmaBytesHeader).c_str());
  }
}

void PathCheck::PrintStep(const char* verdict, const std::string& step,
                          const std::string& detail) {
  std::printf("  %-4s  %-34s %s\n", verdict, step.c_str(), detail.c_str());
  std::fflush(stdout);
}

void PathCheck::AddStep(bool passed, const std::string& step,
                        const std::string& detail) {
  PrintStep(passed ? "PASS" : "FAIL", step, detail);
  if (!passed) {
    ++result_.failed;
  }
}

}  // namespace

CheckResult CheckPath(const CheckTarget& target, size_t path_index) {
  return PathCheck(&target, path_index).Run();
}

}  // namespace verbs3
