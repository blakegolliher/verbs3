// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Requests that move no data of objects: they ask the server something, or tell
// it to do something. They block, and are repeated a few times if that can
// help.
#ifndef VERBS3_CONTROL_REQUEST_H_
#define VERBS3_CONTROL_REQUEST_H_

#include <optional>
#include <string>
#include <string_view>

#include "answer.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "xml.h"

namespace verbs3 {

// A control request after its last attempt.
struct ControlResult {
  Answer answer = Answer::kUnclear;
  // What went wrong, for the user. Empty after a success.
  std::string error;
  // The response to the last attempt.
  S3Response response;
  // The root of the answer, if one was expected.
  XmlElement document;
  // How often the request was sent: 0 if it was cancelled before the first
  // time.
  int attempts = 0;
  // True if any of the attempts had Answer::kUnclear, also if a later one had a
  // clear answer.
  bool any_unclear = false;
};

// Returns a request for an object, or with an empty key, for the bucket.
S3Request MakeRequest(const std::string& method, const std::string& bucket,
                      const std::string& key);

// Sends the request until the answer is clear, but not too often. With an
// `expected_root`, only status 200 with a document that has this root element
// is a success. Throws Error if the request can't be started.
ControlResult RunControlRequest(S3Connection& connection,
                                const S3Request& request,
                                const std::string& expected_root = "");

// Throws Interrupted if the request failed because it was cancelled. Only for
// requests that change nothing, so that it doesn't matter how far they got.
void ThrowIfCancelled(const S3Connection& connection,
                      const ControlResult& result);

// Returns the name of the bucket that an answer is about, if it isn't this one.
// `element` is where the answer has it. Not every server sends it. This also
// returns nothing if `bucket` is the alias of an access point, because S3
// answers with the name of the bucket behind it.
std::optional<std::string> OtherBucket(const XmlElement& answer,
                                       std::string_view element,
                                       const std::string& bucket);

}  // namespace verbs3

#endif  // VERBS3_CONTROL_REQUEST_H_
