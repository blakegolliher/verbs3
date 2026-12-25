// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "support/testing.h"

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "util.h"

namespace verbs3::testing {
namespace {

struct Test {
  const char* name = nullptr;
  void (*function)() = nullptr;
};

std::vector<Test>& AllTests() {
  static std::vector<Test>& tests = *new std::vector<Test>();
  return tests;
}

std::atomic<int> checks{0};
std::atomic<int> failures{0};

// Returns the tests that the arguments of the program select.
std::vector<Test> SelectedTests(int argc, char** argv) {
  if (argc < 2) {
    return AllTests();
  }
  std::vector<Test> selected;
  for (const Test& test : AllTests()) {
    if (std::any_of(argv + 1, argv + argc, [&test](const char* part) {
          return std::strstr(test.name, part) != nullptr;
        })) {
      selected.push_back(test);
    }
  }
  return selected;
}

// Runs one test in this process. Returns the exit code for it.
int RunTest(const Test& test) {
  try {
    test.function();
  } catch (const std::exception& e) {
    Report(false, test.name, 0, std::string("exception: ") + e.what());
  }
  // A test that checked nothing must not look like a success.
  const bool passed = failures == 0 && checks > 0;
  std::printf("%s  %s, %d checks\n", passed ? "ok  " : "FAIL", test.name,
              checks.load());
  std::fflush(stdout);
  return passed ? 0 : 1;
}

// Returns everything that was written to the file, and closes it.
std::string TakeContent(std::FILE* file) {
  std::string content;
  std::fseek(file, 0, SEEK_SET);
  char buffer[4096];
  while (const size_t size = std::fread(buffer, 1, sizeof(buffer), file)) {
    content.append(buffer, size);
  }
  std::fclose(file);
  return content;
}

// A process that runs one test.
struct Child {
  const Test* test = nullptr;
  std::FILE* output = nullptr;
};

void PrintResult(const Child& child, int status) {
  std::fputs(TakeContent(child.output).c_str(), stdout);
  if (WIFSIGNALED(status)) {
    std::printf("FAIL  %s, killed by signal %d\n", child.test->name,
                WTERMSIG(status));
  } else if (WEXITSTATUS(status) > 1) {  // For example from a sanitizer.
    std::printf("FAIL  %s, exit code %d\n", child.test->name,
                WEXITSTATUS(status));
  }
}

// Runs each test in a process of its own. Returns how many failed.
int RunInProcesses(const std::vector<Test>& tests) {
  const size_t limit = std::clamp(std::thread::hardware_concurrency(), 2U, 8U);
  std::map<pid_t, Child> running;
  int failed = 0;
  size_t next = 0;
  while (next < tests.size() || !running.empty()) {
    if (next < tests.size() && running.size() < limit) {
      const Child child = {&tests[next++], std::tmpfile()};
      std::fflush(stdout);
      const pid_t pid = fork();
      if (pid == 0) {
        dup2(fileno(child.output), STDOUT_FILENO);
        dup2(fileno(child.output), STDERR_FILENO);
        std::exit(RunTest(*child.test));
      }
      running[pid] = child;
      continue;
    }
    int status = 0;
    const pid_t pid = wait(&status);
    failed += status == 0 ? 0 : 1;
    PrintResult(running.at(pid), status);
    running.erase(pid);
  }
  return failed;
}

// Sends what is printed on stdout to a file while it exists.
class StdoutCapture {
 public:
  StdoutCapture() : file_(std::tmpfile()) {
    std::fflush(stdout);
    stdout_before_ = dup(STDOUT_FILENO);
    dup2(fileno(file_), STDOUT_FILENO);
  }
  ~StdoutCapture() { Stop(); }
  StdoutCapture(const StdoutCapture&) = delete;
  StdoutCapture& operator=(const StdoutCapture&) = delete;

  // Ends the capture. Returns what was printed.
  std::string Stop() {
    if (file_ == nullptr) {
      return "";
    }
    std::fflush(stdout);
    dup2(stdout_before_, STDOUT_FILENO);
    close(stdout_before_);
    return TakeContent(std::exchange(file_, nullptr));
  }

 private:
  std::FILE* file_;
  int stdout_before_ = -1;
};

}  // namespace

Registration::Registration(const char* name, void (*function)()) {
  AllTests().push_back({name, function});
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
  StdoutCapture capture;
  function();
  return capture.Stop();
}

int RunTests(int argc, char** argv) {
  const std::vector<Test> tests = SelectedTests(argc, argv);
  if (tests.size() == 1) {
    return RunTest(tests.front());
  }
  const int failed = RunInProcesses(tests);
  std::printf("%zu tests, %d failed\n", tests.size(), failed);
  // A filter that matches nothing must not look like a success.
  return !tests.empty() && failed == 0 ? 0 : 1;
}

}  // namespace verbs3::testing
