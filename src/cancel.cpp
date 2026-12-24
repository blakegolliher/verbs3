// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "cancel.h"

#include <algorithm>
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

void sleepUnless(const CancelFlag* cancel, double seconds)
{
    static constexpr double LONGEST_NAP = 0.02;
    const double end = now() + seconds;
    for(double left = seconds; left > 0 && !(cancel && *cancel); left = end - now())
        usleep(useconds_t(std::min(left, LONGEST_NAP) * 1e6) + 1);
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
