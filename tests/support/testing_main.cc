// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
//   <test program> [part of a test's name]...
//
// Every test runs in a process of its own, several at the same time. A crash
// then hides no other test.
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <thread>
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

// Returns the exit code for this test.
int Run(const Test& test) {
  try {
    test.function();
  } catch (const std::exception& e) {
    Report(false, test.name, 0, std::string("exception: ") + e.what());
  }
  // A test that checked nothing must not look like a success.
  const bool ok = failures == 0 && checks > 0;
  std::printf("%s  %s, %d checks\n", ok ? "ok  " : "FAIL", test.name,
              checks.load());
  std::fflush(stdout);
  return ok ? 0 : 1;
}

struct Child {
  const Test* test;
  std::FILE* output;
};

void Print(const Child& child, int status) {
  std::rewind(child.output);
  char line[4096];
  while (std::fgets(line, sizeof(line), child.output) != nullptr) {
    std::fputs(line, stdout);
  }
  if (WIFSIGNALED(status)) {
    std::printf("FAIL  %s, killed by signal %d\n", child.test->name,
                WTERMSIG(status));
  } else if (WEXITSTATUS(status) > 1) {  // for example from a sanitizer
    std::printf("FAIL  %s, exit code %d\n", child.test->name,
                WEXITSTATUS(status));
  }
  std::fclose(child.output);
}

// Returns how many failed.
int RunAll(const std::vector<Test>& tests) {
  const size_t limit = std::clamp(std::thread::hardware_concurrency(), 2u, 8u);
  std::map<pid_t, Child> running;
  int failed = 0;
  for (size_t next = 0; next < tests.size() || !running.empty();) {
    if (next < tests.size() && running.size() < limit) {
      const Child child{&tests[next++], std::tmpfile()};
      std::fflush(stdout);
      const pid_t pid = fork();
      if (pid == 0) {
        dup2(fileno(child.output), STDOUT_FILENO);
        dup2(fileno(child.output), STDERR_FILENO);
        std::exit(Run(*child.test));
      }
      running[pid] = child;
      continue;
    }
    int status = 0;
    const pid_t pid = wait(&status);
    failed += status == 0 ? 0 : 1;
    Print(running.at(pid), status);
    running.erase(pid);
  }
  return failed;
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

std::string OutputOf(const std::function<void()>& function) {
  std::fflush(stdout);
  std::FILE* const file = std::tmpfile();
  const int before = dup(STDOUT_FILENO);
  dup2(fileno(file), STDOUT_FILENO);
  const auto restore = [&] {
    std::fflush(stdout);
    dup2(before, STDOUT_FILENO);
    close(before);
  };
  try {
    function();
  } catch (...) {
    restore();
    std::fclose(file);
    throw;
  }
  restore();
  std::string text;
  std::rewind(file);
  for (int c = std::fgetc(file); c != EOF; c = std::fgetc(file)) {
    text += static_cast<char>(c);
  }
  std::fclose(file);
  return text;
}

}  // namespace verbs3::testing

int main(int argc, char** argv) {
  using namespace verbs3::testing;
  std::vector<Test> selected;
  for (const Test& test : Tests()) {
    if (Selected(test.name, argc, argv)) {
      selected.push_back(test);
    }
  }
  if (selected.size() == 1) {  // in this process, for a debugger
    return Run(selected[0]);
  }
  const int failed = RunAll(selected);
  std::printf("%zu tests, %d failed\n", selected.size(), failed);
  // A filter that matches nothing must not look like a success.
  return !selected.empty() && failed == 0 ? 0 : 1;
}
