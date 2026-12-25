// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "support/fake_home.h"

#include <cstdlib>
#include <string>

namespace verbs3 {

FakeHome::FakeHome() {
  for (const char* const name :
       {"AWS_ACCESS_KEY_ID", "AWS_SECRET_ACCESS_KEY", "AWS_SESSION_TOKEN",
        "AWS_PROFILE", "AWS_REGION", "AWS_DEFAULT_REGION",
        "AWS_ENDPOINT_URL_S3", "AWS_ENDPOINT_URL", "AWS_CONFIG_FILE",
        "AWS_SHARED_CREDENTIALS_FILE", "AWS_CA_BUNDLE", "SSL_CERT_FILE"}) {
    unsetenv(name);
  }
  Set("HOME", directory_.path());
}

void FakeHome::Set(const char* name, const std::string& value) const {
  setenv(name, value.c_str(), /*overwrite=*/1);
}

void FakeHome::SetKeys() const {
  Set("AWS_ACCESS_KEY_ID", "fake");
  Set("AWS_SECRET_ACCESS_KEY", "fake");
}

}  // namespace verbs3
