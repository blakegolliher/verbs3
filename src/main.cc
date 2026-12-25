// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include <cstdio>
#include <exception>

#include "bench.h"
#include "cancel.h"
#include "check.h"
#include "cp.h"
#include "exit_code.h"
#include "options.h"
#include "sync.h"

namespace verbs3 {
namespace {

// Runs the command. Returns the exit code of the program.
int Run(const Options& options) {
  switch (options.command) {
    case Command::kCheck:
      return RunCheck(options);
    case Command::kCp:
      return RunCp(options);
    case Command::kSync:
      return RunSync(options);
    case Command::kBench:
      return RunBench(options);
    case Command::kHelp:
      std::fputs(Usage().c_str(), stdout);
      return 0;
    case Command::kVersion:
      std::printf("verbs3 %s\n", VERBS3_VERSION);
      return 0;
    case Command::kNone:
      break;
  }
  if (!options.arguments.empty()) {
    std::fprintf(stderr, "verbs3: unknown command '%s'\n\n",
                 options.arguments.front().c_str());
  }
  std::fputs(Usage().c_str(), stderr);
  return kUsageExitCode;
}

}  // namespace
}  // namespace verbs3

int main(int argc, char** argv) {
  verbs3::InstallSignalHandlers();
  try {
    return verbs3::Run(verbs3::ParseArguments({argv + 1, argv + argc}));
  } catch (const std::exception& e) {
    std::fflush(stdout);
    std::fprintf(stderr, "verbs3: %s\n", e.what());
    return verbs3::interrupted ? verbs3::kInterruptedExitCode
                               : verbs3::kFailureExitCode;
  }
}
