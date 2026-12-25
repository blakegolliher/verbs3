// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include <cstdio>
#include <exception>

#include "cancel.h"
#include "commands.h"
#include "options.h"

namespace verbs3 {
namespace {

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
      fputs(Usage().c_str(), stdout);
      return 0;
    case Command::kVersion:
      printf("verbs3 %s\n", VERBS3_VERSION);
      return 0;
    case Command::kNone:
      break;
  }
  if (!options.args.empty()) {
    fprintf(stderr, "verbs3: unknown command '%s'\n\n",
            options.args[0].c_str());
  }
  fputs(Usage().c_str(), stderr);
  return 2;
}

}  // namespace
}  // namespace verbs3

int main(int argc, char** argv) {
  verbs3::InstallSignalHandlers();
  try {
    return verbs3::Run(verbs3::ParseArguments({argv + 1, argv + argc}));
  } catch (const std::exception& e) {
    fflush(stdout);
    fprintf(stderr, "verbs3: %s\n", e.what());
    return verbs3::interrupted ? 130 : 1;
  }
}
