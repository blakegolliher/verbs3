// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "s3_url.h"

#include <cstddef>
#include <string>
#include <string_view>

#include "util.h"

namespace verbs3 {
namespace {

constexpr std::string_view kScheme = "s3://";

}  // namespace

std::string FormatS3Url(const std::string& bucket, const std::string& key) {
  return std::string(kScheme) + bucket + "/" + key;
}

bool IsS3Url(std::string_view text) { return text.starts_with(kScheme); }

S3Url ParseS3Url(const std::string& url) {
  S3Url result;
  if (IsS3Url(url)) {
    const std::string rest = url.substr(kScheme.size());
    const size_t slash = rest.find('/');
    result.bucket = rest.substr(0, slash);
    if (slash != std::string::npos) {
      result.key = rest.substr(slash + 1);
    }
  }
  if (result.bucket.empty()) {
    throw Error("not an S3 URL (s3://bucket/key): " + url);
  }
  return result;
}

S3Url ParseS3Prefix(const std::string& url) {
  S3Url result = ParseS3Url(url);
  if (!result.key.empty() && !result.key.ends_with('/')) {
    result.key += '/';
  }
  return result;
}

}  // namespace verbs3
