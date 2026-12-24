// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "cancel.h"

#include <csignal>
#include <unistd.h>

CancelFlag interrupted{false};

static void onSignal(int)
{
    if(interrupted.exchange(true))
        _exit(130);
}

void installSignalHandlers()
{
    struct sigaction action{};
    action.sa_handler = onSignal;
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
    signal(SIGPIPE, SIG_IGN);
}

void throwIfInterrupted()
{
    if(interrupted)
        throw Interrupted();
}

double retryDelay(int failures)
{
    switch(failures) {
        case 1: return 0.1;
        case 2: return 0.4;
        case 3: return 1.6;
        default: return 5;
    }
}
