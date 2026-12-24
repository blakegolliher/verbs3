// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "nic.h"
#include "options.h"
#include "plan.h"
#include "rdma.h"
#include "s3.h"

// What every command sets up first: configuration, NICs and, unless over TCP, RDMA.
struct Session {
    S3Config s3;
    std::vector<Nic> nics; // empty if TCP was asked for and the route uses no RDMA NIC
    std::unique_ptr<Rdma> rdma; // null for TCP

    Session(const Options& opt, bool rdma); // throws Error
    std::string about() const; // NICs and RDMA settings, for the user
    // The buffers for this many requests of up to this size, with all that the user chose. Throws Error.
    BufferPlan plan(const Options& opt, uint64_t requestSize, uint64_t requests = UINT64_MAX) const;

private:
    void chooseNics(const Options& opt);
};
