// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the answer to a request means, and whether to ask again.
#ifndef VERBS3_ANSWER_H_
#define VERBS3_ANSWER_H_

#include <string>

#include "s3_message.h"

namespace verbs3 {

// What an answer says about its request.
enum class Answer {
  kSuccess,
  // The server refused, but may accept the same request later.
  kTransientError,
  kPermanentError,
  // There was no answer, or none that makes sense, so the server may or may not
  // have acted.
  kUnclear,
};

// Returns what the status and the error code of the response say. S3 can report
// an error in the body of a success, and this doesn't look for one there.
Answer Classify(const S3Response& response);

// Returns true if a data request that failed is worth another attempt. It isn't
// if the server declines RDMA.
bool IsRetryable(const S3Response& response, bool used_rdma);

// Returns true if a server that answers with this error code may accept the
// same request later.
bool IsTransient(const std::string& error_code);

}  // namespace verbs3

#endif  // VERBS3_ANSWER_H_
