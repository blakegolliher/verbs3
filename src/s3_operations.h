// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// S3's control operations: everything except moving data. These functions block
// and repeat a request a few times if that can help. If the operation failed,
// they throw Error, or Interrupted if the connection was cancelled. Two of them
// return what went wrong instead. They throw Error only if they couldn't even
// send a request.
#ifndef VERBS3_S3_OPERATIONS_H_
#define VERBS3_S3_OPERATIONS_H_

#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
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

// Judges by the status and the error code. Doesn't look for an error behind a
// success.
Answer Classify(const S3Response& response);

// Returns true if a data request that failed is worth another attempt. It isn't
// if the server declines RDMA.
bool Retryable(const S3Response& response, bool used_rdma);

struct ObjectInfo {
  uint64_t size = 0;
  std::string etag;
};

// Returns nothing if there is no such object.
std::optional<ObjectInfo> HeadObject(S3Connection& connection,
                                     const std::string& bucket,
                                     const std::string& key);

// Calls `visit` for every object with this prefix. Never holds more than one
// page, however many objects there are.
void ListObjects(S3Connection& connection, const std::string& bucket,
                 const std::string& prefix,
                 const std::function<void(const ListedObject&)>& visit);

struct VersioningStatus {
  bool known = false;
  // "", "Enabled" or "Suspended", or why it isn't known.
  std::string text;
};

VersioningStatus GetVersioningStatus(S3Connection& connection,
                                     const std::string& bucket);

// Returns why the data of an object may still be there after this answer to a
// DELETE without a version, or an empty string.
std::string KeptVersionProblem(const S3Response& deletion);

// Without a `version`, deletes the current object. If the bucket turns out to
// keep the data as an old version, that is an error, too. Returns what went
// wrong, or an empty string.
std::string DeleteObject(S3Connection& connection, const std::string& bucket,
                         const std::string& key,
                         const std::string& version = "");

// Starts a multipart upload. Returns its ID.
std::string CreateUpload(S3Connection& connection, const std::string& bucket,
                         const std::string& key);

// What CompleteUpload() throws if nobody can tell whether the object exists.
class OutcomeUnknown : public Error {
 public:
  using Error::Error;
};

// Makes an object of the parts with these ETags. Returns only if the server
// confirmed that the object is complete. If its answer names a bucket and a
// key, they must be these. Not every server names them.
void CompleteUpload(S3Connection& connection, const std::string& bucket,
                    const std::string& key, const std::string& id,
                    const std::vector<std::string>& etags);

// Returns true if nothing is left of the upload, or false if that isn't sure.
bool AbortUpload(S3Connection& connection, const std::string& bucket,
                 const std::string& key, const std::string& id);

}  // namespace verbs3

#endif  // VERBS3_S3_OPERATIONS_H_
