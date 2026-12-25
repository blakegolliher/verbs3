// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "s3_url.h"

#include "util.h"

namespace verbs3 {

S3Url ParseS3Url(const std::string& url) {
  const std::string rest = url.starts_with("s3://") ? url.substr(5) : "";
  const size_t slash = rest.find('/');
  S3Url u{rest.substr(0, slash),
          slash == rest.npos ? "" : rest.substr(slash + 1)};
  if (u.bucket.empty()) {
    throw Error("not an S3 URL (s3://bucket/key): " + url);
  }
  return u;
}

S3Url ParseS3Prefix(const std::string& url) {
  S3Url u = ParseS3Url(url);
  if (!u.key.empty() && u.key.back() != '/') {
    u.key += '/';
  }
  return u;
}

}  // namespace verbs3
