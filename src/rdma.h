// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The client side of S3 over RDMA: register memory and describe it to the server in a token.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "nic.h"
#include "protocol.h"

struct RdmaSettings {
    int trafficClass = -1; // only used if the system sets none; -1: 0
    uint32_t dcKey = DEFAULT_DC_KEY;
};

// A memory range that the server can read and write. The access ends when this is destroyed.
class RdmaBuffer {
public:
    virtual ~RdmaBuffer() = default;
    // Describe `size` bytes at `offset`, to be reached through the given NIC. Can be called from any thread.
    virtual std::string token(uint64_t offset, uint64_t size, size_t nic) = 0;
};

class Rdma {
public:
    virtual ~Rdma() = default;
    virtual std::unique_ptr<RdmaBuffer> registerBuffer(void* buf, uint64_t size) = 0; // on every NIC
    virtual std::string describe() const = 0;
};

std::unique_ptr<Rdma> openRdma(const std::vector<Nic>& nics, const RdmaSettings& settings); // throws Error
void requireRdmaLibraries(); // throws Error that says which package to install
