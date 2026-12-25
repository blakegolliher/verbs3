// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "s3_operations.h"

#include <curl/curl.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cancel.h"
#include "listing.h"
#include "protocol.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "s3_url.h"
#include "util.h"
#include "xml.h"

namespace verbs3 {
namespace {

// Much more than a page with 1,000 keys can take.
constexpr size_t kMaxListingPageBytes = 64 * kMib;

// A control request after its last attempt.
struct Operation {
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
  // True if an attempt, not only the last one, got no answer that makes sense.
  bool unclear = false;
};

// Returns true if the server may accept the same request later.
bool IsTransient(const std::string& error_code) {
  return error_code == "InternalError" || error_code == "RequestTimeout" ||
         error_code == "ServiceUnavailable" || error_code == "SlowDown";
}

// Returns a request for an object, or with an empty key, for the bucket.
S3Request MakeRequest(const char* method, const std::string& bucket,
                      const std::string& key) {
  S3Request request;
  request.method = method;
  request.bucket = bucket;
  request.key = key;
  return request;
}

// Fills in what the response means: the answer, the error and the document.
// This is the only place that decides whether a control request succeeded.
void Judge(Operation& operation, const std::string& expected_root) {
  const S3Response& response = operation.response;
  operation.answer = Classify(response);
  operation.error = response.ErrorText();
  if (operation.answer != Answer::kSuccess || expected_root.empty()) {
    return;
  }
  std::optional<XmlElement> root = ParseXml(response.body);
  if (root && root->name == expected_root) {
    operation.document = std::move(*root);
    return;
  }
  // S3 may notice an error only after it sent the status.
  if (const std::optional<ServerError> stated =
          ParseServerError(response.body)) {
    operation.answer = IsTransient(stated->code) ? Answer::kTransientError
                                                 : Answer::kPermanentError;
    operation.error = stated->Text();
    return;
  }
  operation.answer = Answer::kUnclear;
  operation.error = "the server's answer is not a " + expected_root;
}

// Sends the request until the answer is clear, but not too often. If the answer
// to a success is a document, its root element must be `expected_root`. Throws
// Error if the request can't be started.
Operation Perform(S3Connection& connection, const S3Request& request,
                  const std::string& expected_root = "") {
  Operation operation;
  operation.error = "cancelled";
  while (!connection.Cancelled()) {
    operation.response = connection.Run(request);
    ++operation.attempts;
    Judge(operation, expected_root);
    const bool is_unclear = operation.answer == Answer::kUnclear;
    operation.unclear = operation.unclear || is_unclear;
    const bool can_help =
        is_unclear || operation.answer == Answer::kTransientError;
    if (!can_help || operation.attempts == kMaxAttempts ||
        connection.Cancelled()) {
      break;
    }
    if (connection.IsVerbose()) {
      std::fprintf(stderr, "retrying %s %s: %s\n", request.method.c_str(),
                   FormatS3Url(request.bucket, request.key).c_str(),
                   operation.error.c_str());
    }
    connection.Pause(RetryDelay(operation.attempts));
  }
  return operation;
}

// Throws Interrupted if the operation failed because it was cancelled. Only for
// operations that change nothing, so that it doesn't matter how far they got.
void ThrowIfCancelled(const S3Connection& connection,
                      const Operation& operation) {
  if (operation.answer != Answer::kSuccess && connection.Cancelled()) {
    throw Interrupted();
  }
}

// Returns true if this is the alias of an access point. S3 answers with the
// name of the bucket behind it, never with the alias that was asked for. No
// bucket can have such a name:
// https://docs.aws.amazon.com/AmazonS3/latest/userguide/bucketnamingrules.html
bool IsAccessPoint(const std::string& bucket) {
  constexpr std::string_view kReservedEndings[] = {
      "-s3alias", "--op-s3", "--ol-s3", "--xa-s3", ".mrap"};
  return std::any_of(
      std::begin(kReservedEndings), std::end(kReservedEndings),
      [&bucket](std::string_view ending) { return bucket.ends_with(ending); });
}

// Returns what else than `expected` the elements with this name contain, or
// nothing. Not every server sends them, so they may be missing. Spaces matter,
// because they can be a part of a key.
std::optional<std::string> Contradiction(const XmlElement& answer,
                                         std::string_view element,
                                         const std::string& expected) {
  for (const XmlElement& child : answer.children) {
    if (child.name == element && child.text != expected) {
      return child.text;
    }
  }
  return std::nullopt;
}

// Returns true for errors that rule out that an earlier attempt completed the
// upload: it still exists, with parts that don't fit.
bool ProvesIncomplete(const Operation& operation) {
  const std::optional<ServerError> stated =
      ParseServerError(operation.response.body);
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

// Returns why it is unknown whether the upload was completed, or nothing if it
// certainly was. Throws Error if it certainly wasn't.
std::optional<std::string> CompletionDoubt(const Operation& operation,
                                           const std::string& bucket,
                                           const std::string& key) {
  if (operation.answer != Answer::kSuccess) {
    // If the upload is gone, that can be the work of an earlier attempt. An
    // object with this name proves nothing: it can be older, even if it has the
    // same size.
    const bool gone_after_retry =
        operation.response.status == kHttpNotFound && operation.attempts > 1;
    if (!gone_after_retry &&
        (!operation.unclear || ProvesIncomplete(operation))) {
      throw Error("cannot complete the multipart upload of " +
                  FormatS3Url(bucket, key) + ": " + operation.error);
    }
    return operation.error;
  }
  // An answer about something else, say from a confused proxy, says nothing
  // about this object. An older one with the same name and size may still be
  // there.
  std::optional<std::string> other =
      Contradiction(operation.document, "Key", key);
  if (!other && !IsAccessPoint(bucket)) {
    other = Contradiction(operation.document, "Bucket", bucket);
  }
  if (other) {
    return "the server's answer is about '" + *other + "' instead";
  }
  return std::nullopt;
}

// Asks for one page of a listing. Throws Error that doesn't say what the
// listing was for, or Interrupted.
ListingPage GetListingPage(S3Connection& connection, const std::string& bucket,
                           const std::string& prefix,
                           const std::string& continuation_token) {
  S3Request request = MakeRequest("GET", bucket, "");
  request.max_body = kMaxListingPageBytes;
  request.query = {
      {"list-type", "2"}, {"prefix", prefix}, {"encoding-type", "url"}};
  if (!continuation_token.empty()) {
    request.query.push_back({"continuation-token", continuation_token});
  }
  const Operation operation = Perform(connection, request, "ListBucketResult");
  ThrowIfCancelled(connection, operation);
  if (operation.answer != Answer::kSuccess) {
    throw Error(operation.error);
  }
  const std::optional<std::string> other =
      Contradiction(operation.document, "Name", bucket);
  if (other && !IsAccessPoint(bucket)) {
    throw Error("the server listed the bucket '" + *other + "' instead");
  }
  return ParseListingPage(operation.document);
}

}  // namespace

Answer Classify(const S3Response& response) {
  if (response.HttpSucceeded()) {
    return Answer::kSuccess;
  }
  if (!response.sent) {
    // If there is no connection from this address, that won't change.
    return response.curl == CURLE_INTERFACE_FAILED ? Answer::kPermanentError
                                                   : Answer::kTransientError;
  }
  const int status = response.status;
  // 502 and 504 come from a gateway that got no answer from the server behind
  // it.
  if (response.curl != CURLE_OK || status == 0 || status == kHttpBadGateway ||
      status == kHttpGatewayTimeout) {
    return Answer::kUnclear;
  }
  if (status == kHttpRequestTimeout || status == kHttpTooManyRequests ||
      status == kHttpInternalServerError || status == kHttpServiceUnavailable) {
    return Answer::kTransientError;
  }
  const std::optional<ServerError> stated = ParseServerError(response.body);
  return stated && IsTransient(stated->code) ? Answer::kTransientError
                                             : Answer::kPermanentError;
}

bool Retryable(const S3Response& response, bool used_rdma) {
  switch (response.curl) {
    case CURLE_INTERFACE_FAILED:
    case CURLE_ABORTED_BY_CALLBACK:  // It was cancelled.
    case CURLE_WRITE_ERROR:          // The body is none that we asked for.
      return false;
    default:
      break;
  }
  const RdmaReply reply = ClassifyReply(response.Header(kRdmaReplyHeader));
  const bool knows_no_rdma =
      reply == RdmaReply::kAbsent && IsSuccessStatus(response.status);
  if (used_rdma && (reply == RdmaReply::kDeclined || knows_no_rdma)) {
    return false;
  }
  // After a success the payload was incomplete, so that is worth it, too.
  return Classify(response) != Answer::kPermanentError;
}

std::optional<ObjectInfo> HeadObject(S3Connection& connection,
                                     const std::string& bucket,
                                     const std::string& key) {
  const Operation operation =
      Perform(connection, MakeRequest("HEAD", bucket, key));
  if (operation.response.status == kHttpNotFound) {
    return std::nullopt;
  }
  ThrowIfCancelled(connection, operation);
  if (operation.answer != Answer::kSuccess) {
    throw Error("HEAD " + FormatS3Url(bucket, key) + ": " + operation.error);
  }
  const std::string length = operation.response.Header("content-length");
  const std::optional<uint64_t> size = ParseByteCount(length);
  if (!size) {
    throw Error("HEAD " + FormatS3Url(bucket, key) +
                ": the server didn't say how long the object is, its "
                "Content-Length is " +
                (length.empty() ? "missing" : "'" + length + "'"));
  }
  return ObjectInfo{*size, operation.response.Header("etag")};
}

void ListObjects(S3Connection& connection, const std::string& bucket,
                 const std::string& prefix,
                 const std::function<void(const ListedObject&)>& visit) {
  const std::string failure =
      "cannot list " + FormatS3Url(bucket, prefix) + ": ";
  // The tokens of all pages so far, so that a list that never ends is noticed.
  std::set<std::string> tokens;
  std::string token;
  do {
    ListingPage page;
    try {
      page = GetListingPage(connection, bucket, prefix, token);
    } catch (const Interrupted&) {
      throw;
    } catch (const Error& e) {
      throw Error(failure + e.what());
    }
    token = page.next_token;
    if (!token.empty() && !tokens.insert(token).second) {
      throw Error(failure + "the server wants to send the same page again");
    }
    for (const ListedObject& object : page.objects) {
      visit(object);
    }
  } while (!token.empty());
}

VersioningStatus GetVersioningStatus(S3Connection& connection,
                                     const std::string& bucket) {
  S3Request request = MakeRequest("GET", bucket, "");
  request.query = {{"versioning", ""}};
  const Operation operation =
      Perform(connection, request, "VersioningConfiguration");
  ThrowIfCancelled(connection, operation);
  if (operation.answer != Answer::kSuccess) {
    return {.status = std::nullopt, .problem = operation.error};
  }
  // There is none if it was never enabled.
  const std::string status = operation.document.Value("Status");
  if (status.empty() || status == "Enabled" || status == "Suspended") {
    return {.status = status, .problem = ""};
  }
  return {.status = std::nullopt,
          .problem = "the server says '" + status + "'"};
}

std::string KeptVersionProblem(const S3Response& deletion) {
  const bool kept = deletion.Header("x-amz-delete-marker") == "true" ||
                    !deletion.Header("x-amz-version-id").empty();
  return kept ? "the bucket keeps old versions of its objects, so the data can "
                "still be there"
              : "";
}

std::string DeleteObject(S3Connection& connection, const std::string& bucket,
                         const std::string& key, const std::string& version) {
  S3Request request = MakeRequest("DELETE", bucket, key);
  if (!version.empty()) {
    request.query = {{"versionId", version}};
  }
  const Operation operation = Perform(connection, request);
  if (operation.answer != Answer::kSuccess &&
      operation.response.status != kHttpNotFound) {
    return operation.error;
  }
  return version.empty() ? KeptVersionProblem(operation.response) : "";
}

std::string CreateUpload(S3Connection& connection, const std::string& bucket,
                         const std::string& key) {
  S3Request request = MakeRequest("POST", bucket, key);
  request.query = {{"uploads", ""}};
  const Operation operation =
      Perform(connection, request, "InitiateMultipartUploadResult");
  if (operation.unclear) {
    // Nobody ever learned its ID, so it can't be aborted.
    std::fprintf(
        stderr,
        "verbs3: a request to start a multipart upload of %s got no answer. An "
        "empty unfinished upload may be left in the bucket.\n",
        FormatS3Url(bucket, key).c_str());
  }
  const std::string id = operation.document.Value("UploadId");
  if (operation.answer != Answer::kSuccess || id.empty()) {
    throw Error("cannot start a multipart upload of " +
                FormatS3Url(bucket, key) + ": " +
                FirstNonEmpty(
                    {operation.error, "the server's answer has no upload ID"}));
  }
  return id;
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
  const Operation operation =
      Perform(connection, request, "CompleteMultipartUploadResult");
  const std::optional<std::string> doubt =
      CompletionDoubt(operation, bucket, key);
  if (doubt) {
    throw OutcomeUnknown("it is unknown whether the multipart upload of " +
                         FormatS3Url(bucket, key) +
                         " was completed: " + *doubt +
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
    const Operation abort = Perform(connection, request);
    const bool was_accepted = abort.answer == Answer::kSuccess ||
                              abort.response.status == kHttpNotFound;
    request.method = "GET";  // This is ListParts.
    const Operation listing = Perform(connection, request);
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
