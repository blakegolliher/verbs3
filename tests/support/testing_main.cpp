// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
//   <test program> [part of a test's name]...
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "support/testing.h"

namespace verbs3::testing {
namespace {

struct Test {
  const char* name;
  void (*function)();
};

std::vector<Test>& Tests() {
  static std::vector<Test> tests;
  return tests;
}

std::atomic<int> checks{0};
std::atomic<int> failures{0};

bool Selected(const char* name, int argc, char** argv) {
  for (int i = 1; i < argc; ++i) {
    if (std::strstr(name, argv[i])) {
      return true;
    }
  }
  return argc < 2;
}

}  // namespace

Registration::Registration(const char* name, void (*function)()) {
  Tests().push_back({name, function});
}

void Report(bool ok, const char* file, int line, const std::string& what) {
  ++checks;
  if (!ok) {
    ++failures;
    std::printf("    %s:%d: %s\n", file, line, what.c_str());
  }
}

std::string ErrorOf(const std::function<void()>& function) {
  try {
    function();
  } catch (const Error& e) {
    return e.what();
  }
  return "";
}

}  // namespace verbs3::testing

int main(int argc, char** argv) {
  using namespace verbs3::testing;
  int run = 0;
  for (const Test& test : Tests()) {
    if (!Selected(test.name, argc, argv)) {
      continue;
    }
    ++run;
    const int before = failures;
    try {
      test.function();
    } catch (const std::exception& e) {
      Report(false, test.name, 0, std::string("exception: ") + e.what());
    }
    std::printf("%s  %s\n", failures == before ? "ok  " : "FAIL", test.name);
    std::fflush(stdout);
  }
  std::printf("%d tests, %d checks, %d failed\n", run, checks.load(),
              failures.load());
  // A filter that matches nothing must not look like a success.
  return run > 0 && failures == 0 ? 0 : 1;
}
