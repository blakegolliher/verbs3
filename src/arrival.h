// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Shows whether a download arrived. The server's word is not enough: when its
// RDMA WRITE fails, it may still answer with success and the full byte count.
// tests/hardware/faults.cc provokes that, with writes that fail completely and
// with writes that stop halfway. So the buffer gets stamps before the request:
// 8 random bytes at each of many fixed places. A stamp that is still there
// afterwards is a strong sign that nothing was written to that place. It is no
// proof, because the object can contain the same 8 bytes, with a probability of
// 1 in 2^64.
//
// What this finds: every gap of 1 KiB or more, wherever it starts. RDMA loses
// whole packets, and they carry 1 KiB or more with every Ethernet MTU from 1500
// up.
//
// What it doesn't find: smaller gaps between two stamps, a missing end of 1 to
// 7 bytes, and wrong data. It is no checksum. Only comparing the content can
// show that a download is right, as "verbs3 check" does.
#ifndef VERBS3_ARRIVAL_H_
#define VERBS3_ARRIVAL_H_

#include <cstddef>
#include <cstdint>

namespace verbs3 {

// The size of a stamp in bytes.
inline constexpr size_t kStampSize = 8;

// How far the starts of two stamps are apart, in bytes.
//
// The CPU touches one cache line in 16 for this, twice. A gap that starts just
// behind the first byte of a stamp must reach over the whole next one, and the
// last stamp can be 7 bytes farther away than the others. So 1 KiB gaps need a
// distance of at most 1024 + 1 - 8 - 7 = 1010 bytes. This is the largest
// multiple of 16 below that.
inline constexpr size_t kStampDistance = 1008;

// Puts stamps into a buffer, which must have at least one byte. Returns their
// seed, which is new every time.
uint64_t StampBuffer(char* buffer, size_t size);

// Returns how many of these stamps are still there. `size` must be the same as
// for StampBuffer().
size_t UnchangedStamps(const char* buffer, size_t size, uint64_t seed);

}  // namespace verbs3

#endif  // VERBS3_ARRIVAL_H_
