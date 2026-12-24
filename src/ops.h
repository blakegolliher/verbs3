// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// S3 control requests. They are plain HTTP, blocking, and retried on transient failures.
#pragma once
#include <ctime>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "s3.h"

struct ObjectInfo {
    uint64_t size = 0;
    std::string etag;
    time_t modified = 0;
};

// What an answer says about its request
enum class Answer {
    kSuccess,
    kTransientError, // the server refused, but may accept the same request later
    kPermanentError,
    kUnclear, // there was no answer, or none that makes sense, so the server may or may not have acted
};
Answer classify(const S3Response& r); // by the status and the error code, without looking for an error behind a success

// Is a data request that failed worth another attempt? Not if the server declines RDMA.
bool retryable(const S3Response& r, bool rdma);

std::optional<ObjectInfo> headObject(S3Conn& c, const std::string& bucket, const std::string& key);
std::map<std::string, ObjectInfo> listPrefix(S3Conn& c, const std::string& bucket, const std::string& prefix);

std::string createUpload(S3Conn& c, const std::string& bucket, const std::string& key);
// Returns only if the server confirmed that the object is complete. Throws OutcomeUnknown if nobody can tell, and any
// other Error if it certainly is not.
void completeUpload(S3Conn& c, const std::string& bucket, const std::string& key, const std::string& id,
    const std::vector<std::string>& etags);
struct OutcomeUnknown : Error {
    using Error::Error;
};
bool abortUpload(S3Conn& c, const std::string& bucket, const std::string& key, const std::string& id);
