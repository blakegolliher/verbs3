// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "buffer.h"

#include <sys/mman.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>

#include "rdma.h"
#include "util.h"

namespace verbs3 {
namespace {

// Returns MAP_FAILED if there is no such memory, and sets errno.
void* MapAnonymous(size_t size, int more_flags) {
  return mmap(nullptr, size, PROT_READ | PROT_WRITE,
              MAP_PRIVATE | MAP_ANONYMOUS | more_flags, -1, 0);
}

// Returns memory that the system can use huge pages for. That needs an aligned
// address, so this maps more, and gives the ends back. Throws Error.
char* MapAligned(size_t size) {
  void* const mapped = MapAnonymous(size + kHugePageSize, /*more_flags=*/0);
  if (mapped == MAP_FAILED) {
    const int error = errno;
    ThrowSystemError(error,
                     "cannot allocate a " + HumanBytes(size) + " buffer");
  }
  const auto address = reinterpret_cast<uintptr_t>(mapped);
  const size_t before = RoundUp(address, kHugePageSize) - address;
  const size_t after = kHugePageSize - before;
  char* const begin = static_cast<char*>(mapped);
  char* const aligned = begin + before;
  if (before > 0) {
    munmap(begin, before);
  }
  if (after > 0) {
    munmap(aligned + size, after);
  }
  // Only advice: without huge pages, everything is slower but works.
  madvise(aligned, size, MADV_HUGEPAGE);
  return aligned;
}

}  // namespace

Mapping::Mapping(size_t size) : size_(size) {
  // From the pool of huge pages, which somebody has to set up.
  void* const reserved = MapAnonymous(size, MAP_HUGETLB);
  has_huge_pages_ = reserved != MAP_FAILED;
  data_ = has_huge_pages_ ? static_cast<char*>(reserved) : MapAligned(size);
  // Here and not in the first request, because that is where the time goes.
  std::memset(data_, 0, size_);
}

Mapping::~Mapping() {
  if (data_ != nullptr) {
    munmap(data_, size_);
  }
}

void Mapping::ReserveAddresses() {
  constexpr int kFlags =
      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE;
  if (mmap(data_, size_, PROT_NONE, kFlags, -1, 0) == MAP_FAILED) {
    ThrowSystemError(errno,
                     "cannot reserve the addresses of a buffer that the server "
                     "may still use");
  }
  data_ = nullptr;
}

TransferBuffer::TransferBuffer(size_t size, Rdma* rdma) : memory_(size) {
  if (rdma != nullptr) {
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

void TransferBuffer::Abandon(std::unique_ptr<TransferBuffer> buffer) noexcept {
  // The list is only there so that checks for leaks find the buffer.
  static std::mutex mutex;
  static TransferBuffer* first = nullptr;
  const std::lock_guard lock(mutex);
  buffer->next_abandoned_ = first;
  first = buffer.release();
}

}  // namespace verbs3
