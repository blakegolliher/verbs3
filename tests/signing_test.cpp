// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Signature Version 4 against AWS's own example. tests/cli/test_signing.py
// compares real requests with botocore.
#include "signing.h"

#include <string>

#include "s3_config.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

// "GET Object" of the documentation, with its published result
TEST(SignatureIsThatOfTheDocumentation) {
  S3Config config;
  config.region = "us-east-1";
  config.access_key = "AKIAIOSFODNN7EXAMPLE";
  config.secret_key = "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY";
  const std::string hash_of_nothing =
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
  SigningKey cache;
  const std::string value =
      Authorization(config, cache, "GET", "/test.txt", "",
                    {{"host", "examplebucket.s3.amazonaws.com"},
                     {"range", "bytes=0-9"},
                     {"x-amz-content-sha256", hash_of_nothing},
                     {"x-amz-date", "20130524T000000Z"}});
  EXPECT_EQ(value.substr(value.rfind('=') + 1),
            "f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41");
}

TEST(NamesAreEncodedForUrls) {
  EXPECT_EQ(UriEncode("a b/\xc3\xbc+%~", true), "a%20b/%C3%BC%2B%25~");
  EXPECT_EQ(UriEncode("a/b", false), "a%2Fb");
}

}  // namespace
}  // namespace verbs3
