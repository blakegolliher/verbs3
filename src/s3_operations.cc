// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "s3_operations.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>

#include "answer.h"
#include "cancel.h"
#include "control_request.h"
#include "listing.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "s3_url.h"
#include "util.h"
#include "xml.h"

namespace verbs3 {
namespace {

// Much more than a page with 1,000 keys can take.
constexpr size_t kMaxListingPageBytes = 64 * kMib;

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
  const ControlResult result =
      RunControlRequest(connection, request, "ListBucketResult");
  ThrowIfCancelled(connection, result);
  if (result.answer != Answer::kSuccess) {
    throw Error(result.error);
  }
  const std::optional<std::string> other =
      Contradiction(result.document, "Name", bucket);
  if (other && !IsAccessPoint(bucket)) {
    throw Error("the server listed the bucket '" + *other + "' instead");
  }
  return ParseListingPage(result.document);
}

}  // namespace

std::optional<ObjectInfo> HeadObject(S3Connection& connection,
                                     const std::string& bucket,
                                     const std::string& key) {
  const ControlResult result =
      RunControlRequest(connection, MakeRequest("HEAD", bucket, key));
  if (result.response.status == kHttpNotFound) {
    return std::nullopt;
  }
  ThrowIfCancelled(connection, result);
  if (result.answer != Answer::kSuccess) {
    throw Error("HEAD " + FormatS3Url(bucket, key) + ": " + result.error);
  }
  const std::string length = result.response.Header("content-length");
  const std::optional<uint64_t> size = ParseUint64(length);
  if (!size) {
    throw Error("HEAD " + FormatS3Url(bucket, key) +
                ": the server didn't say how long the object is, its "
                "Content-Length is " +
                (length.empty() ? "missing" : "'" + length + "'"));
  }
  return ObjectInfo{*size, result.response.Header("etag")};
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
  const ControlResult result =
      RunControlRequest(connection, request, "VersioningConfiguration");
  ThrowIfCancelled(connection, result);
  if (result.answer != Answer::kSuccess) {
    return {.versioning = Versioning::kUnknown, .problem = result.error};
  }
  const std::string repetition = RepetitionProblem(result.document, {"Status"});
  if (!repetition.empty()) {
    return {.versioning = Versioning::kUnknown, .problem = repetition};
  }
  const std::string status = result.document.TrimmedChildText("Status");
  if (status.empty()) {
    return {.versioning = Versioning::kNeverEnabled, .problem = ""};
  }
  if (status == "Enabled") {
    return {.versioning = Versioning::kEnabled, .problem = ""};
  }
  if (status == "Suspended") {
    return {.versioning = Versioning::kSuspended, .problem = ""};
  }
  return {.versioning = Versioning::kUnknown,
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
  const ControlResult result = RunControlRequest(connection, request);
  if (result.answer != Answer::kSuccess &&
      result.response.status != kHttpNotFound) {
    return result.error;
  }
  return version.empty() ? KeptVersionProblem(result.response) : "";
}

}  // namespace verbs3
