// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Did a download really arrive? The server's word is not enough: when its RDMA WRITE fails, it may still
// answer with success and the full byte count. tests/faults.cpp provokes that, with writes that fail
// completely and with writes that stop halfway. So stamp the buffer before the request and look
// afterwards whether stamps are left.
//
// RDMA delivers whole packets, and they are at least 1 KiB (4 KiB with jumbo frames). A stamp in every
// KiB therefore finds every lost packet, wherever it starts, at the cost of touching 1 of 16 cache lines.
#pragma once
#include <cstddef>
#include <cstdint>

constexpr size_t STAMP_DISTANCE = 1024;
uint64_t stampBuffer(char* buf, size_t len);                      // returns the seed, new every time
size_t missingBlocks(const char* buf, size_t len, uint64_t seed); // 0: everything arrived
