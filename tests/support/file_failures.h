// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Makes calls for files fail on demand, with the linker option --wrap. See
// CMakeLists.txt.
#pragma once
#include <string>

namespace verbs3 {

// Every call of this function fails from now on: "open", "fstat",
// "posix_fallocate", "pread", "pwrite", "ftruncate", "fsync" or "rename". With
// EINTR only the next one does.
void FailFileCalls(const std::string& function, int error);
void StopFileFailures();
int FailedFileCalls();

}  // namespace verbs3
