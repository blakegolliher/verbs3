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

// Adds a piece of the body: to the memory for the payload if this is the object
// of a download, otherwise to S3Response::body, which keeps the first
// S3Request::max_body bytes. Returns false if the request didn't ask for this
// data: if it is more than the download, or with RDMA, more than such a message
// can have. Then S3Response::curl_error says so.
bool AddBodyPiece(const S3Request& request, const char* data, size_t size,
                  S3Response& response);

// Returns the head of a request or response without the parts that would allow
// to replay or forge a request.
std::string WithoutSecrets(const std::string& head);

}  // namespace verbs3

#endif  // VERBS3_RESPONSE_PARSER_H_
