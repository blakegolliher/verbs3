// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "cancel.h"

#include <unistd.h>

#include <csignal>

#include "exit_code.h"

namespace verbs3 {
namespace {

void OnSignal(int signal) {
  const bool is_first = !interrupted.exchange(true);
  // A closed terminal can send several SIGHUP, and nobody asked for haste.
  if (!is_first && signal != SIGHUP) {
    _exit(kInterruptedExitCode);
  }
}

}  // namespace

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
CancelFlag interrupted{false};

void InstallSignalHandlers() {
  struct sigaction action{};
  action.sa_handler = OnSignal;
  sigaction(SIGINT, &action, nullptr);
  sigaction(SIGTERM, &action, nullptr);
  // `nohup` ignores it, so that the program goes on without the terminal.
  struct sigaction inherited{};
  sigaction(SIGHUP, nullptr, &inherited);
  if (inherited.sa_handler != SIG_IGN) {
    sigaction(SIGHUP, &action, nullptr);
  }
  signal(SIGPIPE, SIG_IGN);
}

void ThrowIfInterrupted() {
  if (interrupted) {
    throw Interrupted();
  }
}

double RetryDelay(int failures) {
  switch (failures) {
    case 1:
      return 0.1;
    case 2:
      return 0.4;
    case 3:
      return 1.6;
    default:
      return 5;
  }
}

}  // namespace verbs3
