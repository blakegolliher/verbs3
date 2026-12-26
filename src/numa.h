// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Moves threads to the CPUs and the memory that are close to the NICs.
#ifndef VERBS3_NUMA_H_
#define VERBS3_NUMA_H_

#include <vector>

#include "nic.h"

namespace verbs3 {

// Keeps the calling thread, and so all threads that it starts later and the
// memory that they touch first, on the NUMA node of the NICs. Uses only CPUs
// that it may already use, because somebody may have chosen them, for example
// with taskset. Nothing changes if the NICs are on several nodes, if nobody
// knows on which, or if there is no such CPU. This only makes things faster, so
// it doesn't report a failure.
void StayCloseTo(const std::vector<Nic>& nics);

}  // namespace verbs3

#endif  // VERBS3_NUMA_H_
