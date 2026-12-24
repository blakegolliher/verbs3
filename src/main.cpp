// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include <cstdio>
#include <exception>

#include "cancel.h"
#include "commands.h"
#include "options.h"

static int run(const Options& options)
{
    switch(options.command) {
        case Command::kCheck: return runCheck(options);
        case Command::kCp: return runCp(options);
        case Command::kSync: return runSync(options);
        case Command::kBench: return runBench(options);
        case Command::kHelp: fputs(usage().c_str(), stdout); return 0;
        case Command::kVersion: printf("verbs3 %s\n", VERBS3_VERSION); return 0;
        case Command::kNone: break;
    }
    if(!options.args.empty())
        fprintf(stderr, "verbs3: unknown command '%s'\n\n", options.args[0].c_str());
    fputs(usage().c_str(), stderr);
    return 2;
}

int main(int argc, char** argv)
{
    installSignalHandlers();
    try {
        return run(parseArguments({argv + 1, argv + argc}));
    }
    catch(const std::exception& e) {
        fflush(stdout);
        fprintf(stderr, "verbs3: %s\n", e.what());
        return interrupted ? 130 : 1;
    }
}
