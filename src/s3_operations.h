// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What verbs3 asks an S3 server, besides moving data. The functions with a
// connection block, and repeat a request a few times if that can help.
#ifndef VERBS3_S3_OPERATIONS_H_
#define VERBS3_S3_OPERATIONS_H_

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include "listing.h"
#include "s3_connection.h"
#include "s3_message.h"

namespace verbs3 {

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

}  // namespace verbs3

#endif  // VERBS3_S3_OPERATIONS_H_
