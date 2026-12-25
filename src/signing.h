// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Signature Version 4 of S3 requests:
// https://docs.aws.amazon.com/AmazonS3/latest/developerguide/sig-v4-header-based-auth.html
#ifndef VERBS3_SIGNING_H_
#define VERBS3_SIGNING_H_

#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "s3_config.h"

namespace verbs3 {

using StringMap = std::map<std::string, std::string>;
using StringPairs = std::vector<std::pair<std::string, std::string>>;

std::string UriEncode(const std::string& s, bool keep_slash);
// The query of a URL in the form that is signed: encoded and in order
std::string CanonicalQuery(const StringPairs& query);
std::string Sha256Hex(const void* data, size_t size);  // throws Error

struct SigningKey {
  // deriving a key is expensive, and it is valid for a whole day
  std::string date, key;
};
// The value of the Authorization header. Path and query must be encoded as in
// the URL. All of the headers are signed. Their names are in lower case, and
// x-amz-date and x-amz-content-sha256 must be among them.
std::string Authorization(const S3Config& cfg, SigningKey& cache,
                          const std::string& method, const std::string& path,
                          const std::string& query, const StringMap& headers);

}  // namespace verbs3

#endif  // VERBS3_SIGNING_H_
