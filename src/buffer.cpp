// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "buffer.h"

#include <sys/mman.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <mutex>

#include "util.h"

namespace verbs3 {

static void* MapAnonymous(size_t size, int more_flags = 0) {
  return mmap(nullptr, size, PROT_READ | PROT_WRITE,
              MAP_PRIVATE | MAP_ANONYMOUS | more_flags, -1, 0);
}

// Transparent huge pages need an aligned address. So map more, and give the
// ends back.
static char* MapAligned(size_t size) {
  void* const raw = MapAnonymous(size + kHugePage);
  if (raw == MAP_FAILED) {
    throw Error("cannot allocate a " + HumanBytes(size) +
                " buffer: " + strerror(errno));
  }
  const uintptr_t address = reinterpret_cast<uintptr_t>(raw);
  char* const begin = static_cast<char*>(raw);
  char* const aligned = begin + (RoundUp(address, kHugePage) - address);
  const size_t before = static_cast<size_t>(aligned - begin);
  const size_t after = kHugePage - before;
  if (before) {
    munmap(begin, before);
  }
  if (after) {
    munmap(aligned + size, after);
  }
  madvise(aligned, size, MADV_HUGEPAGE);
  return aligned;
}

Mapping::Mapping(size_t size) : length_(size) {
  if (void* const reserved = MapAnonymous(size, MAP_HUGETLB);
      reserved != MAP_FAILED) {
    start_ = static_cast<char*>(reserved);
  } else {
    huge_ = false;
    start_ = MapAligned(size);
  }
  // here and not in the first request, because that is where the time goes
  memset(start_, 0, length_);
}

Mapping::~Mapping() {
  if (start_) {
    munmap(start_, length_);
  }
}

void Mapping::ReserveAddresses() {
  const int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE;
  if (mmap(start_, length_, PROT_NONE, flags, -1, 0) == MAP_FAILED) {
    throw Error(std::string("cannot reserve the addresses of a buffer that the "
                            "server may still use: ") +
                strerror(errno));
  }
  start_ = nullptr;
}

TransferBuffer::TransferBuffer(size_t size, Rdma* rdma) : memory_(size) {
  if (rdma) {
    registration_ = rdma->RegisterBuffer(memory_.data(), RegisteredBytes(size));
  }
}

void TransferBuffer::Retire(std::unique_ptr<TransferBuffer> buffer) {
  try {
    if (buffer->registration_) {
      buffer->registration_->Revoke();
    }
    buffer->registration_.reset();
    buffer->memory_.ReserveAddresses();
  } catch (...) {
    Abandon(std::move(buffer));
    throw;
  }
}

// Keeps the buffer, with whatever is left of its registration. The list is only
// there so that it counts as in use.
void TransferBuffer::Abandon(std::unique_ptr<TransferBuffer> buffer) noexcept {
  static std::mutex mutex;
  static TransferBuffer* first = nullptr;
  const std::lock_guard lock(mutex);
  buffer->next_abandoned_ = first;
  first = buffer.release();
}

}  // namespace verbs3
