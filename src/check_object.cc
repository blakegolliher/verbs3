// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "check_object.h"

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <string>

#include "answer.h"
#include "control_request.h"
#include "s3_config.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "s3_operations.h"
#include "s3_url.h"
#include "scratch.h"
#include "util.h"

namespace verbs3 {
namespace {

// How long deleting the object may take.
constexpr double kDeleteSeconds = 30;

// Returns a key that nobody else uses.
std::string RandomKey(const std::string& parent) {
  uint64_t number = 0;
  FillRandom(&number, sizeof(number));
  return parent + kCheckKeyStart + StrFormat("%016" PRIx64, number);
}

}  // namespace

CheckObject::CheckObject(const S3Config* s3, const S3Url& parent)
    : s3_(s3), bucket_(parent.bucket), key_(RandomKey(parent.key)) {}

S3Request CheckObject::RequestFor(const std::string& method,
                                  const Payload& payload) const {
  S3Request request = MakeRequest(method, bucket_, key_);
  request.payload = payload;
  return request;
}

void CheckObject::UploadStarted() { state_ = State::kUnclear; }

void CheckObject::UploadEnded(const S3Response& response) {
  switch (Classify(response)) {
    case Answer::kSuccess:
      state_ = State::kStored;
      break;
    case Answer::kUnclear:
      state_ = State::kUnclear;
      break;
    case Answer::kTransientError:
    case Answer::kPermanentError:
      state_ = State::kRefused;
      break;
  }
  version_ = CreatedVersion(response);
}

bool CheckObject::Delete() const noexcept {
  if (state_ == State::kNeverSent) {
    return true;
  }
  try {
    DeleteOrThrow();
    return true;
  } catch (const std::exception& e) {
    std::printf("  note  could not delete the test object s3://%s/%s: %s\n",
                bucket_.c_str(), key_.c_str(), e.what());
    return false;
  }
}

void CheckObject::DeleteOrThrow() const {
  // A connection of its own, which goes on after Ctrl-C.
  S3Connection connection(s3_, /*index=*/0);
  connection.CancelAt(Now() + kDeleteSeconds);
  std::string problem = DeleteObject(connection, bucket_, key_, version_);
  if (state_ == State::kUnclear) {
    connection.Pause(kLateUploadSeconds);
    problem = DeleteObject(connection, bucket_, key_, version_);
    std::printf(
        "  note  the upload got no clear answer. If the server still stores it "
        "later, the test object %s stays\n",
        FormatS3Url(bucket_, key_).c_str());
  }
  if (!problem.empty()) {
    throw Error(problem);
  }
}

}  // namespace verbs3
