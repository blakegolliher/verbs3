// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "cancel.h"

#include <unistd.h>

#include <csignal>

namespace verbs3 {
namespace {

// 128 plus the number of SIGINT, as shells do it.
constexpr int kInterruptedExitCode = 130;

void OnSignal(int /*signal*/) {
  if (interrupted.exchange(true)) {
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
