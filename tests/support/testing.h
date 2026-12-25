// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Just enough of a test framework: TEST() registers a test, the EXPECT macros
// report failures and go on, and RunTests() runs everything. The macros are
// named like those of GoogleTest that do the same.
#ifndef VERBS3_TESTS_SUPPORT_TESTING_H_
#define VERBS3_TESTS_SUPPORT_TESTING_H_

#include <functional>
#include <sstream>
#include <string>

namespace verbs3::testing {

// Makes a test known to RunTests(). `name` must outlive the program.
class Registration {
 public:
  Registration(const char* name, void (*function)());
  Registration(const Registration&) = delete;
  Registration& operator=(const Registration&) = delete;
};

// Counts one check, and prints `what` if it failed. Any thread can call it.
void Report(bool ok, const char* file, int line, const std::string& what);

// Ends the test, which can't check anything on this machine for this reason.
// The result of the program says so.
[[noreturn]] void Skip(const std::string& reason);

// Counts one check, which compares both values. Prints them if it failed.
template <typename Comparison, typename Got, typename Want>
void ReportComparison(Comparison is_right, const Got& got, const Want& want,
                      const char* file, int line, const char* expression) {
  std::ostringstream text;
  text << expression;
  const bool ok = is_right(got, want);
  if (!ok) {
    text << "\n      got  " << got << "\n      want " << want;
  }
  Report(ok, file, line, text.str());
}

// Counts one check, which looks for `part` in `text`. Prints both if it failed.
void ReportContains(const std::string& text, const std::string& part,
                    const char* file, int line);

// Returns the message of the Error that `function` throws, or an empty string
// if it throws none.
std::string ErrorOf(const std::function<void()>& function);

// Returns what `function` prints on stdout.
std::string OutputOf(const std::function<void()>& function);

// For EngineConfig::retry_delay, in tests that don't want to wait.
inline double RetryAlmostAtOnce(int /*failures*/) { return 0.001; }

// What a test program returns if a test was skipped and none failed.
inline constexpr int kSkippedExitCode = 77;

// Runs the tests whose names contain one of the arguments, or all without any.
// Returns the exit code of the program: 0, 1 if a test failed, or
// kSkippedExitCode.
//
// Every test runs in a process of its own, and several at the same time. So a
// crash hides no other test. A single test runs in this process, for a
// debugger.
int RunTests(int argc, char** argv);

}  // namespace verbs3::testing

#define TEST(name)                                                        \
  static void name();                                                     \
  static const ::verbs3::testing::Registration registration_##name(#name, \
                                                                   name); \
  static void name()

#define EXPECT(condition) \
  ::verbs3::testing::Report((condition), __FILE__, __LINE__, #condition)
// The same with another text for the failure.
#define EXPECT_OR_SAY(condition, message) \
  ::verbs3::testing::Report((condition), __FILE__, __LINE__, (message))
// These three also print the values.
#define EXPECT_EQ(got, want)                                            \
  ::verbs3::testing::ReportComparison(std::equal_to<>(), (got), (want), \
                                      __FILE__, __LINE__, #got " == " #want)
#define EXPECT_LT(got, limit)                                                  \
  ::verbs3::testing::ReportComparison(std::less<>(), (got), (limit), __FILE__, \
                                      __LINE__, #got " < " #limit)
#define EXPECT_GE(got, limit)                                                 \
  ::verbs3::testing::ReportComparison(std::greater_equal<>(), (got), (limit), \
                                      __FILE__, __LINE__, #got " >= " #limit)
// Passes if the text contains `part`.
#define EXPECT_CONTAINS(text, part) \
  ::verbs3::testing::ReportContains((text), (part), __FILE__, __LINE__)
// Passes if evaluating the statement throws an Error that contains `part`.
#define EXPECT_ERROR(statement, part)                                  \
  do {                                                                 \
    const std::string message_ =                                       \
        ::verbs3::testing::ErrorOf([&] { statement; });                \
    ::verbs3::testing::Report(                                         \
        message_.find(part) != std::string::npos && !message_.empty(), \
        __FILE__, __LINE__,                                            \
        #statement " fails with '" + std::string(part) + "', got: '" + \
            message_ + "'");                                           \
  } while (false)

#endif  // VERBS3_TESTS_SUPPORT_TESTING_H_
