// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Just enough of a test framework: TEST() registers a test, the EXPECT macros
// report failures and go on, and RunTests() runs everything.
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
};

// Counts one check, and prints `what` if it failed. Any thread can call it.
void Report(bool ok, const char* file, int line, const std::string& what);

template <typename Got, typename Want>
void ExpectEqual(const Got& got, const Want& want, const char* file, int line,
                 const char* expression) {
  std::ostringstream text;
  text << expression;
  const bool ok = got == want;
  if (!ok) {
    text << "\n      got  " << got << "\n      want " << want;
  }
  Report(ok, file, line, text.str());
}

// Returns the message of the Error that `function` throws, or an empty string
// if it throws none.
std::string ErrorOf(const std::function<void()>& function);

// Returns what `function` prints on stdout.
std::string OutputOf(const std::function<void()>& function);

// Runs the tests whose names contain one of the arguments, or all without any.
// Returns the exit code of the program.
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
#define EXPECT_EQ(got, want)                                        \
  ::verbs3::testing::ExpectEqual((got), (want), __FILE__, __LINE__, \
                                 #got " == " #want)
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
