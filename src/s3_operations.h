// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// S3's control operations: everything except moving data. The functions with a
// connection block, and repeat a request a few times if that can help.
#ifndef VERBS3_S3_OPERATIONS_H_
#define VERBS3_S3_OPERATIONS_H_

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "listing.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "util.h"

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

// What a server says about an object without sending it.
struct ObjectInfo {
  uint64_t size = 0;
  // With the quotes. Empty if the server didn't send it.
  std::string etag;
};

// Returns what the server says about the object, or nothing if there is no such
// object. Throws Error, or Interrupted if the connection was cancelled.
std::optional<ObjectInfo> HeadObject(S3Connection& connection,
                                     const std::string& bucket,
                                     const std::string& key);

// Calls `visit` for every object with this prefix. Never holds more than one
// page, however many objects there are. Throws Error, or Interrupted if the
// connection was cancelled.
void ListObjects(S3Connection& connection, const std::string& bucket,
                 const std::string& prefix,
                 const std::function<void(const ListedObject&)>& visit);

// Whether a bucket keeps the old versions of its objects.
struct VersioningStatus {
  // "Enabled", "Suspended", or empty if versioning was never enabled. Nothing
  // if that is unknown.
  std::optional<std::string> status;
  // Why it is unknown, for the user.
  std::string problem;
};

// Returns what the server says about the bucket. That it doesn't say it is no
// error. Throws Error if the request can't be started, or Interrupted if the
// connection was cancelled.
VersioningStatus GetVersioningStatus(S3Connection& connection,
                                     const std::string& bucket);

// Returns why the data of an object may still be there after this answer to a
// DELETE without a version, or an empty string.
std::string KeptVersionProblem(const S3Response& deletion);

// Deletes a version of an object, or without a `version`, the current object.
// If the bucket turns out to keep the data as an old version, that is a
// failure, too. Returns what went wrong, or an empty string. Throws Error only
// if the request can't be started.
std::string DeleteObject(S3Connection& connection, const std::string& bucket,
                         const std::string& key,
                         const std::string& version = "");

// Starts a multipart upload. Returns its ID. Throws Error. If an attempt gets
// no answer, there may be an upload with an unknown ID, which nobody can abort.
// This prints a warning then, also if a later attempt succeeds.
std::string CreateUpload(S3Connection& connection, const std::string& bucket,
                         const std::string& key);

// Says that nobody can tell whether a multipart upload was completed.
class OutcomeUnknown : public Error {
 public:
  explicit OutcomeUnknown(const std::string& what) : Error(what) {}
};

// Makes an object of the parts with these ETags. Returns only if the server
// confirmed that the object is complete. If its answer names a bucket and a
// key, they must be these. Not every server names them. Throws OutcomeUnknown
// if nobody can tell whether the object is complete, and any other Error if it
// certainly is not.
void CompleteUpload(S3Connection& connection, const std::string& bucket,
                    const std::string& key, const std::string& id,
                    const std::vector<std::string>& etags);

// Deletes the parts of an unfinished multipart upload. Returns as soon as
// nothing is left of it. Throws Error with the reason if that isn't sure.
void AbortUpload(S3Connection& connection, const std::string& bucket,
                 const std::string& key, const std::string& id);

}  // namespace verbs3

#endif  // VERBS3_S3_OPERATIONS_H_
