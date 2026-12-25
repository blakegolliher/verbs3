// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// How the user gets to see single requests: in errors, and with -v.
#ifndef VERBS3_REQUEST_LOG_H_
#define VERBS3_REQUEST_LOG_H_

#include <string>

#include "s3_message.h"
#include "source.h"

namespace verbs3 {

// Returns text like "PUT s3://bucket/key (offset 0, 1024 bytes)".
std::string Describe(const Task& task);

// Prints what the answer to a data request says, and with `with_headers` also
// everything that went over the connection except the payload.
void LogRequest(const Task& task, const S3Response& response,
                bool with_headers);

}  // namespace verbs3

#endif  // VERBS3_REQUEST_LOG_H_
