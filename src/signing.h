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
#include <string_view>
#include <utility>
#include <vector>

#include "s3_config.h"

namespace verbs3 {

// Texts by name, such as headers.
using StringMap = std::map<std::string, std::string>;
// The same in a certain order, and with any number of texts for a name.
using StringPairs = std::vector<std::pair<std::string, std::string>>;

// Returns the text as a part of a URL.
std::string UriEncode(std::string_view text);
// Does the same, but leaves every '/' as it is.
std::string UriEncodePath(std::string_view path);
// Returns the query of a URL in the form that is signed: encoded and in order.
std::string CanonicalQuery(const StringPairs& query);

// Returns the SHA-256 hash of the data, in hexadecimal digits. Throws Error.
std::string Sha256Hex(const void* data, size_t size);

// Signs requests as one user. Only one thread at a time may use it.
class Signer {
 public:
  // `config` must outlive this.
  explicit Signer(const S3Config* config) : config_(config) {}
  Signer(const Signer&) = delete;
  Signer& operator=(const Signer&) = delete;

  // Returns the value of the Authorization header. Path and query must be
  // encoded as in the URL. All of the headers are signed. Their names are in
  // lower case, and x-amz-date and x-amz-content-sha256 must be among them.
  // Throws Error.
  std::string Authorization(const std::string& method, const std::string& path,
                            const std::string& query, const StringMap& headers);

 private:
  const S3Config* const config_;
  // The key that signs the requests of the day key_date_. Deriving one is
  // expensive.
  std::string key_;
  std::string key_date_;
};

}  // namespace verbs3

#endif  // VERBS3_SIGNING_H_
