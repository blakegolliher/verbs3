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

// True for failures that are worth another attempt. A server that declines RDMA is not one of them.
bool retryable(const S3Response& r, bool rdma);

std::optional<ObjectInfo> headObject(S3Conn& c, const std::string& bucket, const std::string& key);
std::map<std::string, ObjectInfo> listPrefix(S3Conn& c, const std::string& bucket, const std::string& prefix);

std::string createUpload(S3Conn& c, const std::string& bucket, const std::string& key);
void completeUpload(S3Conn& c, const std::string& bucket, const std::string& key, const std::string& id,
    const std::vector<std::string>& etags, uint64_t size);
bool abortUpload(S3Conn& c, const std::string& bucket, const std::string& key, const std::string& id);
