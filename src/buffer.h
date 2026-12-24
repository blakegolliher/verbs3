// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The memory for the payload of a request, and how it ends.
#pragma once
#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>

#include "protocol.h"
#include "rdma.h"

inline constexpr size_t HUGE_PAGE = 2 * 1024 * 1024;

// Zeroed memory of its own, of huge pages if there are any. The size must be a multiple of HUGE_PAGE.
class Mapping {
public:
    explicit Mapping(size_t size); // throws Error
    ~Mapping();
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;

    char* data() const { return start; }
    size_t size() const { return length; }
    bool hasHugePages() const { return huge; }

    // Gives the memory back but keeps the addresses until the program ends: nothing else gets them, and every access
    // fails. Throws Error if that isn't possible, and changes nothing then.
    void reserveAddresses();

private:
    char* start = nullptr; // null: only the addresses are left, or nothing
    const size_t length;
    bool huge = true;
};

// A server that got a token may read or write the buffer until its registration ends, also long after the client gave
// up on the request. So there are two ways to end a buffer:
// - The destructor is for a buffer that no server can still use.
// - retire() is for the buffer of a failed or abandoned RDMA request. Ending the registration alone isn't enough: the
//   NIC may give the same key to the next one, and the system the same address to the next buffer. Then the old token
//   would be valid again, for somebody else's data. So the addresses stay reserved.
class TransferBuffer {
public:
    TransferBuffer(size_t size, Rdma* rdma); // null: only for HTTP. Throws Error.

    // How much of a buffer each NIC registers: all of it, or as much as a token can describe
    static size_t registeredBytes(size_t size) { return std::min<size_t>(size, MAX_TOKEN_BYTES); }

    char* data() const { return memory.data(); }
    bool hasHugePages() const { return memory.hasHugePages(); }
    std::string token(size_t size, size_t nic) const { return registration->token(0, size, nic); }

    // Throws Error if a late access can't be ruled out. The buffer then stays as it is until the program ends.
    static void retire(std::unique_ptr<TransferBuffer> buffer);

private:
    static void abandon(std::unique_ptr<TransferBuffer> buffer) noexcept;

    Mapping memory;
    std::unique_ptr<RdmaBuffer> registration; // below the memory, so that it ends first
    TransferBuffer* nextAbandoned = nullptr;
};
