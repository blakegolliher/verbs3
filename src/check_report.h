// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the user gets to see of the test of a path.
#ifndef VERBS3_CHECK_REPORT_H_
#define VERBS3_CHECK_REPORT_H_

#include <string>

#include "s3_message.h"

namespace verbs3 {

// Prints the steps of a test, and counts those that didn't pass.
class CheckReport {
 public:
  // See Options::verbosity.
  explicit CheckReport(int verbosity) : verbosity_(verbosity) {}

  // Prints whether a step passed, with what was seen.
  void AddStep(bool passed, const std::string& step, const std::string& detail);
  // Prints that a step can't be done here, and why.
  void AddUnconfirmed(const std::string& step, const std::string& reason);
  // Prints something that is neither good nor bad.
  static void AddNote(const std::string& subject, const std::string& text);

  // These two explain a request with -v, and print nothing without it.
  void LogToken(const std::string& token, Direction direction) const;
  void LogResponse(const S3Request& request, const S3Response& response) const;

  // Return how many steps there were with a wrong result, and how many that
  // can't be done.
  int failed() const { return failed_; }
  int unconfirmed() const { return unconfirmed_; }

 private:
  const int verbosity_;
  int failed_ = 0;
  int unconfirmed_ = 0;
};

}  // namespace verbs3

#endif  // VERBS3_CHECK_REPORT_H_
