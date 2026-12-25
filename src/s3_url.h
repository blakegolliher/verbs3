// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include <string>

namespace verbs3 {

struct S3Url {
    std::string bucket, key;
};
S3Url ParseS3Url(const std::string& url);    // throws Error
S3Url ParseS3Prefix(const std::string& url); // the same, but the key is empty or ends with '/'

} // namespace verbs3
