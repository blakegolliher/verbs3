// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// S3 control requests. They are plain HTTP, blocking, and retried on transient
// failures.
#ifndef VERBS3_OPS_H_
#define VERBS3_OPS_H_

#include <ctime>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "s3.h"
#include "xml.h"

namespace verbs3 {

struct ObjectInfo {
  uint64_t size = 0;
  std::string etag;
};

// What an answer says about its request
enum class Answer {
  kSuccess,
  kTransientError,  // the server refused, but may accept the same request later
  kPermanentError,
  // there was no answer, or none that makes sense, so the server may or may not
  // have acted
  kUnclear,
};
// by the status and the error code, without looking for an error behind a
// success
Answer Classify(const S3Response& r);

// Is a data request that failed worth another attempt? Not if the server
// declines RDMA.
bool Retryable(const S3Response& r, bool rdma);

std::optional<ObjectInfo> HeadObject(S3Conn& c, const std::string& bucket,
                                     const std::string& key);

struct ListedObject {
  std::string key;
  uint64_t size = 0;
  time_t modified = 0;
};
struct ListingPage {
  std::vector<ListedObject> objects;
  // the token to ask for the next page with, empty: this is the last one
  std::string next;
};
// throws Error if anything in it is missing or makes no sense
ListingPage ParseListingPage(const XmlElement& root);
// Calls visit() for every object with this prefix. It never holds more than one
// page, however many objects there are.
void ListObjects(S3Conn& c, const std::string& bucket,
                 const std::string& prefix,
                 const std::function<void(const ListedObject&)>& visit);

struct VersioningStatus {
  bool known = false;
  std::string text;  // "", "Enabled" or "Suspended", or why it isn't known
};
VersioningStatus GetVersioningStatus(S3Conn& c, const std::string& bucket);
// Why the data of an object may still be there after this answer to a DELETE
// without a version, or an empty string
std::string KeptVersionProblem(const S3Response& deletion);

// Without a version, deletes the current object. If the bucket turns out to
// keep the data as an old version, that is an error too. Returns what went
// wrong, or an empty string.
std::string DeleteObject(S3Conn& c, const std::string& bucket,
                         const std::string& key,
                         const std::string& version = "");

std::string CreateUpload(S3Conn& c, const std::string& bucket,
                         const std::string& key);
// Returns only if the server confirmed that the object is complete. If its
// answer names a bucket and a key, they must be these. Not every server names
// them. Throws OutcomeUnknown if nobody can tell, and any other Error if it
// certainly is not.
void CompleteUpload(S3Conn& c, const std::string& bucket,
                    const std::string& key, const std::string& id,
                    const std::vector<std::string>& etags);
struct OutcomeUnknown : Error {
  using Error::Error;
};
bool AbortUpload(S3Conn& c, const std::string& bucket, const std::string& key,
                 const std::string& id);

}  // namespace verbs3

#endif  // VERBS3_OPS_H_
