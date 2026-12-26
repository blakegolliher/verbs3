// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Puts a response together from the pieces in which it arrives.
#ifndef VERBS3_RESPONSE_PARSER_H_
#define VERBS3_RESPONSE_PARSER_H_

#include <cstddef>
#include <string>

#include "s3_message.h"

namespace verbs3 {

// Adds a line of the head. If it is a status line, it begins the response anew:
// what came before was only a 100 Continue. S3Response::response_head gets a
// copy if `keeps_head` is true.
void AddHeadLine(const std::string& line, bool keeps_head,
                 S3Response& response);

// Adds a piece of the body: to the memory for the payload if this is the
// object, otherwise to S3Response::body. Returns false if it is nothing that
// the request asked for. Then S3Response::curl_error says why.
bool AddBodyPiece(const S3Request& request, const char* data, size_t size,
                  S3Response& response);

// Returns the head of a request or response without the parts that would allow
// to replay or forge a request.
std::string WithoutSecrets(const std::string& head);

}  // namespace verbs3

#endif  // VERBS3_RESPONSE_PARSER_H_
