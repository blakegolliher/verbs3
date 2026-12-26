// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "control_request.h"

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "answer.h"
#include "cancel.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "s3_url.h"
#include "util.h"
#include "xml.h"

namespace verbs3 {
namespace {

// Fills in what the response means: the answer, the error and the document.
void Judge(ControlResult& result, const std::string& expected_root) {
  const S3Response& response = result.response;
  result.answer = Classify(response);
  result.error = AnswerProblem(response);
  if (result.answer != Answer::kSuccess || expected_root.empty()) {
    return;
  }
  if (response.status != kHttpOk) {
    result.answer = Answer::kUnclear;
    result.error = StrFormat("HTTP %d instead of 200 with a %s",
                             response.status, expected_root.c_str());
    return;
  }
  std::optional<XmlElement> root = ParseXml(response.body);
  if (root && root->name == expected_root) {
    result.document = std::move(*root);
    return;
  }
  // S3 may notice an error only after it sent the status.
  if (const std::optional<ServerError> stated =
          ParseServerError(response.body)) {
    result.answer = IsTransient(stated->code) ? Answer::kTransientError
                                              : Answer::kPermanentError;
    result.error = stated->Text();
    return;
  }
  result.answer = Answer::kUnclear;
  result.error = "the server's answer is not a " + expected_root;
}

// Returns true if this is the alias of an access point. No bucket can have such
// a name:
// https://docs.aws.amazon.com/AmazonS3/latest/userguide/bucketnamingrules.html
bool IsAccessPoint(const std::string& bucket) {
  constexpr std::string_view kReservedEndings[] = {
      "-s3alias", "--op-s3", "--ol-s3", "--xa-s3", ".mrap"};
  return std::any_of(
      std::begin(kReservedEndings), std::end(kReservedEndings),
      [&bucket](std::string_view ending) { return bucket.ends_with(ending); });
}

}  // namespace

S3Request MakeRequest(const std::string& method, const std::string& bucket,
                      const std::string& key) {
  S3Request request;
  request.method = method;
  request.bucket = bucket;
  request.key = key;
  return request;
}

ControlResult RunControlRequest(S3Connection& connection,
                                const S3Request& request,
                                const std::string& expected_root) {
  ControlResult result;
  result.error = "cancelled";
  while (!connection.Cancelled()) {
    result.response = connection.Run(request);
    ++result.attempts;
    Judge(result, expected_root);
    result.any_unclear =
        result.any_unclear || result.answer == Answer::kUnclear;
    if (!CanAskAgain(result.answer, result.response) ||
        result.attempts == kMaxAttempts || connection.Cancelled()) {
      break;
    }
    if (connection.IsVerbose()) {
      std::fprintf(stderr, "retrying %s %s: %s\n", request.method.c_str(),
                   FormatS3Url(request.bucket, request.key).c_str(),
                   result.error.c_str());
    }
    connection.Pause(RetryDelay(result.attempts));
  }
  return result;
}

void ThrowIfCancelled(const S3Connection& connection,
                      const ControlResult& result) {
  if (result.answer != Answer::kSuccess && connection.Cancelled()) {
    throw Interrupted();
  }
}

std::optional<std::string> OtherBucket(const XmlElement& answer,
                                       std::string_view element,
                                       const std::string& bucket) {
  return IsAccessPoint(bucket) ? std::nullopt
                               : Contradiction(answer, element, bucket);
}

}  // namespace verbs3
