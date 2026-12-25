// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "support/fake_home.h"

#include <cstdlib>

namespace verbs3 {

FakeHome::FakeHome() {
  setenv("HOME", directory_.path().c_str(), /*overwrite=*/1);
  setenv("AWS_ACCESS_KEY_ID", "fake", /*overwrite=*/1);
  setenv("AWS_SECRET_ACCESS_KEY", "fake", /*overwrite=*/1);
}

}  // namespace verbs3
