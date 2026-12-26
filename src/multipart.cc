// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "multipart.h"

#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "answer.h"
#include "control_request.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "s3_url.h"
#include "util.h"
#include "xml.h"

namespace verbs3 {
namespace {

// Returns true for errors that rule out that an earlier attempt completed the
// upload: it still exists, with parts that don't fit.
bool ProvesIncomplete(const ControlResult& result) {
  const std::optional<ServerError> stated =
      ParseServerError(result.response.body);
  return stated &&
         (stated->code == "InvalidPart" || stated->code == "InvalidPartOrder" ||
          stated->code == "EntityTooSmall");
}

// Returns the body of a request that completes a multipart upload.
std::string CompletionDocument(const std::vector<std::string>& etags) {
  std::string xml =
      "<CompleteMultipartUpload "
      "xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">";
  int number = 0;
  for (const std::string& etag : etags) {
    ++number;
    xml += "<Part><PartNumber>" + std::to_string(number) +
           "</PartNumber><ETag>" + XmlEscape(etag) + "</ETag></Part>";
  }
  return xml + "</CompleteMultipartUpload>";
}

// Returns why this document isn't about this object, or an empty string. An
// answer about something else, say from a confused proxy, says nothing about
// what became of ours.
std::string IdentityProblem(const XmlElement& document,
                            const std::string& bucket, const std::string& key) {
  std::optional<std::string> other = Contradiction(document, "Key", key);
  if (!other && !IsAccessPoint(bucket)) {
    other = Contradiction(document, "Bucket", bucket);
  }
  return other ? "the server's answer is about '" + *other + "' instead" : "";
}

// Returns why the answer to a request that starts an upload has no ID that can
// be used, or an empty string. Another object's ID must not be used for
// anything, not even to abort that upload: it may be somebody else's.
std::string StartProblem(const ControlResult& result, const std::string& bucket,
                         const std::string& key) {
  const std::string problem = FirstNonEmpty(
      {result.error, IdentityProblem(result.document, bucket, key),
       RepetitionProblem(result.document, {"UploadId"})});
  const bool has_id = !result.document.RawChildText("UploadId").empty();
  return problem.empty() && !has_id ? "the server's answer has no upload ID"
                                    : problem;
}

// Returns why it is unknown whether the upload was completed, or an empty
// string if it certainly was. Throws Error if it certainly wasn't.
std::string CompletionDoubt(const ControlResult& result,
                            const std::string& bucket, const std::string& key) {
  if (result.answer == Answer::kSuccess) {
    // An older object with the same name and size may still be there.
    return IdentityProblem(result.document, bucket, key);
  }
  // If the upload is gone, that can be the work of an earlier attempt. An
  // object with this name proves nothing: it can be older, even if it has the
  // same size.
  const bool gone_after_retry =
      result.response.status == kHttpNotFound && result.attempts > 1;
  if (!gone_after_retry && (!result.any_unclear || ProvesIncomplete(result))) {
    throw Error("cannot complete the multipart upload of " +
                FormatS3Url(bucket, key) + ": " + result.error);
  }
  return result.error;
}

}  // namespace

std::string CreateUpload(S3Connection& connection, const std::string& bucket,
                         const std::string& key) {
  S3Request request = MakeRequest("POST", bucket, key);
  request.query = {{"uploads", ""}};
  const ControlResult result =
      RunControlRequest(connection, request, "InitiateMultipartUploadResult");
  const std::string problem = StartProblem(result, bucket, key);
  // The server may have started an upload whose ID nobody here knows.
  const bool may_be_left =
      result.any_unclear ||
      (result.answer == Answer::kSuccess && !problem.empty());
  const std::string url = FormatS3Url(bucket, key);
  if (may_be_left) {
    std::fprintf(stderr,
                 "verbs3: a request to start a multipart upload of %s got no "
                 "clear answer. An empty unfinished upload may be left in the "
                 "bucket.\n",
                 url.c_str());
  }
  if (!problem.empty()) {
    throw Error("cannot start a multipart upload of " + url + ": " + problem);
  }
  return result.document.RawChildText("UploadId");
}

void CompleteUpload(S3Connection& connection, const std::string& bucket,
                    const std::string& key, const std::string& id,
                    const std::vector<std::string>& etags) {
  // S3 may need minutes to put thousands of parts together.
  constexpr int kPatienceSeconds = 600;
  const std::string document = CompletionDocument(etags);
  S3Request request = MakeRequest("POST", bucket, key);
  request.patience_seconds = kPatienceSeconds;
  request.query = {{"uploadId", id}};
  request.payload = HttpUpload{document.data(), document.size()};
  const ControlResult result =
      RunControlRequest(connection, request, "CompleteMultipartUploadResult");
  const std::string doubt = CompletionDoubt(result, bucket, key);
  if (!doubt.empty()) {
    throw OutcomeUnknown("it is unknown whether the multipart upload of " +
                         FormatS3Url(bucket, key) + " was completed: " + doubt +
                         ". Check the object before you use it or upload it "
                         "again. The upload ID is " +
                         id);
  }
}

void AbortUpload(S3Connection& connection, const std::string& bucket,
                 const std::string& key, const std::string& id) {
  constexpr int kMaxRounds = 10;
  constexpr double kPauseSeconds = 0.2;
  S3Request request = MakeRequest("DELETE", bucket, key);
  request.query = {{"uploadId", id}};
  std::string problem = "there was no time left for it";
  // A part that was in flight can still land after the abort, so this looks
  // whether something is left, and aborts again.
  for (int round = 1; round <= kMaxRounds && !connection.Cancelled(); ++round) {
    request.method = "DELETE";
    const ControlResult abort = RunControlRequest(connection, request);
    const bool was_accepted = abort.answer == Answer::kSuccess ||
                              abort.response.status == kHttpNotFound;
    request.method = "GET";  // This is ListParts.
    const ControlResult listing = RunControlRequest(connection, request);
    const int found = listing.response.status;
    // Looking needs a permission of its own. Without it, a second abort has to
    // be enough.
    if (found == kHttpNotFound ||
        (found == kHttpForbidden && was_accepted && round > 1)) {
      return;
    }
    if (!was_accepted) {
      problem = abort.error;
    } else if (listing.answer == Answer::kSuccess) {
      problem = "the server accepted that, but still has the upload";
    } else {
      problem = "it is unknown whether it is gone: " + listing.error;
    }
    connection.Pause(kPauseSeconds);
  }
  throw Error(problem);
}

}  // namespace verbs3
