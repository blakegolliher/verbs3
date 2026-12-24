// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "buffer.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <sys/mman.h>

#include "util.h"

static void* mapAnonymous(size_t size, int moreFlags = 0)
{
    return mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | moreFlags, -1, 0);
}

// Transparent huge pages need an aligned address. So map more, and give the ends back.
static char* mapAligned(size_t size)
{
    void* const raw = mapAnonymous(size + HUGE_PAGE);
    if(raw == MAP_FAILED)
        throw Error("cannot allocate a " + humanBytes(size) + " buffer: " + strerror(errno));
    char* const begin = static_cast<char*>(raw);
    char* const aligned = begin + (roundUp(uintptr_t(raw), HUGE_PAGE) - uintptr_t(raw));
    const size_t before = size_t(aligned - begin), after = HUGE_PAGE - before;
    if(before)
        munmap(begin, before);
    if(after)
        munmap(aligned + size, after);
    madvise(aligned, size, MADV_HUGEPAGE);
    return aligned;
}

Mapping::Mapping(size_t size) : length(size)
{
    if(void* const reserved = mapAnonymous(size, MAP_HUGETLB); reserved != MAP_FAILED) {
        start = static_cast<char*>(reserved);
    } else {
        huge = false;
        start = mapAligned(size);
    }
    memset(start, 0, length); // here and not in the first request, because that is where the time goes
}

Mapping::~Mapping()
{
    if(start)
        munmap(start, length);
}

void Mapping::reserveAddresses()
{
    const int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE;
    if(mmap(start, length, PROT_NONE, flags, -1, 0) == MAP_FAILED)
        throw Error(std::string("cannot reserve the addresses of a buffer that the server may still use: ") +
            strerror(errno));
    start = nullptr;
}

TransferBuffer::TransferBuffer(size_t size, Rdma* rdma) : memory(size)
{
    if(rdma)
        registration = rdma->registerBuffer(memory.data(), std::min<uint64_t>(size, MAX_TOKEN_BYTES));
}

void TransferBuffer::retire(std::unique_ptr<TransferBuffer> buffer)
{
    try {
        if(buffer->registration)
            buffer->registration->revoke();
        buffer->registration.reset();
        buffer->memory.reserveAddresses();
    }
    catch(...) {
        abandon(std::move(buffer));
        throw;
    }
}

// Keeps the buffer, with whatever is left of its registration. The list is only there so that it counts as in use.
void TransferBuffer::abandon(std::unique_ptr<TransferBuffer> buffer) noexcept
{
    static std::mutex mutex;
    static TransferBuffer* first = nullptr;
    const std::lock_guard lock(mutex);
    buffer->nextAbandoned = first;
    first = buffer.release();
}
