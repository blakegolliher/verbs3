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

// Returns the signature of "GET Object" in the documentation, on this date.
std::string SignExample(Signer& signer, const std::string& date) {
  const std::string hash_of_nothing =
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
  const std::string value =
      signer.Authorization("GET", "/test.txt", /*query=*/"",
                           {{"host", "examplebucket.s3.amazonaws.com"},
                            {"range", "bytes=0-9"},
                            {"x-amz-content-sha256", hash_of_nothing},
                            {"x-amz-date", date}});
  return value.substr(value.rfind('=') + 1);
}

TEST(SignatureIsThatOfTheDocumentation) {
  S3Config config;
  config.region = "us-east-1";
  config.access_key = "AKIAIOSFODNN7EXAMPLE";
  config.secret_key = "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY";
  const std::string published =
      "f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41";
  const std::string date = "20130524T000000Z";
  Signer signer(&config);
  EXPECT_EQ(SignExample(signer, date), published);
  // It keeps a key for the day, and has to make another one for the next.
  EXPECT_EQ(SignExample(signer, date), published);
  const std::string next_date = "20130525T000000Z";
  Signer fresh_signer(&config);
  EXPECT_EQ(SignExample(signer, next_date),
            SignExample(fresh_signer, next_date));
  EXPECT_EQ(SignExample(signer, date), published);
}

TEST(NamesAreEncodedForUrls) {
  EXPECT_EQ(UriEncodePath("a b/\xc3\xbc+%~"), "a%20b/%C3%BC%2B%25~");
  EXPECT_EQ(UriEncode("a/b"), "a%2Fb");
}

}  // namespace
}  // namespace verbs3
