// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_S3_URL_H_
#define VERBS3_S3_URL_H_

#include <string>

namespace verbs3 {

struct S3Url {
  std::string bucket, key;
};
S3Url ParseS3Url(const std::string& url);  // throws Error
// the same, but the key is empty or ends with '/'
S3Url ParseS3Prefix(const std::string& url);

}  // namespace verbs3

#endif  // VERBS3_S3_URL_H_
