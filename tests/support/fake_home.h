// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_TESTS_SUPPORT_FAKE_HOME_H_
#define VERBS3_TESTS_SUPPORT_FAKE_HOME_H_

#include "support/temporary_directory.h"

namespace verbs3 {

// What a command finds when a new user with S3 keys runs it: an empty home
// directory, and the keys in the environment. The environment stays like that,
// because every test has a process of its own.
class FakeHome {
 public:
  // Throws Error.
  FakeHome();

  const TemporaryDirectory& directory() const { return directory_; }

 private:
  const TemporaryDirectory directory_;
};

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_FAKE_HOME_H_
