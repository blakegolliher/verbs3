// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The memory for the payload of a request, and how it ends.
#ifndef VERBS3_BUFFER_H_
#define VERBS3_BUFFER_H_

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>

#include "protocol.h"
#include "rdma.h"
#include "util.h"

namespace verbs3 {

// The size of a huge page on x86_64, in bytes.
inline constexpr size_t kHugePageSize = 2 * kMib;

// Zeroed memory of its own, of huge pages if there are any. The size must be a
// multiple of kHugePageSize.
class Mapping {
 public:
  // Throws Error.
  explicit Mapping(size_t size);
  Mapping(const Mapping&) = delete;
  Mapping& operator=(const Mapping&) = delete;
  ~Mapping();

  char* data() const { return data_; }
  // Returns true if it has huge pages of its own, and not only those that the
  // system may give it later.
  bool HasHugePages() const { return has_huge_pages_; }

  // Gives the memory back but keeps the addresses until the program ends:
  // nothing else gets them, and every access fails. Throws Error if that isn't
  // possible, and changes nothing then.
  void ReserveAddresses();

 private:
  // Null if only the addresses are left.
  char* data_ = nullptr;
  const size_t size_;
  bool has_huge_pages_ = false;
};

// A server that got a token may read or write the buffer until its registration
// ends, also long after the client gave up on the request. So there are two
// ways to end a buffer:
// - The destructor is for a buffer that no server can still use.
// - Retire() is for the buffer of a failed or abandoned RDMA request. Ending
//   the registration alone isn't enough: the NIC may give the same key to the
//   next one, and the system the same address to the next buffer. Then the old
//   token would be valid again, for somebody else's data. So the addresses stay
//   reserved.
class TransferBuffer {
 public:
  // Without `rdma`, the buffer is only for HTTP. Otherwise it registers the
  // memory there, and `rdma` must outlive this. Throws Error.
  TransferBuffer(size_t size, Rdma* rdma);
  TransferBuffer(const TransferBuffer&) = delete;
  TransferBuffer& operator=(const TransferBuffer&) = delete;

  // Returns how much of a buffer each NIC registers: all of it, or as much as a
  // token can describe.
  static size_t RegisteredBytes(size_t size) {
    return std::min<size_t>(size, kMaxTokenBytes);
  }

  char* data() const { return memory_.data(); }
  bool HasHugePages() const { return memory_.HasHugePages(); }
  // Returns the token for the first `size` bytes, to be reached through the NIC
  // with this index. Only for a buffer that is registered. Throws Error if so
  // many aren't.
  std::string Token(size_t size, size_t nic_index) const {
    return registration_->Token(/*offset=*/0, size, nic_index);
  }

  // Ends a buffer that a server may still use. It must not be null. Throws
  // Error if a late access can't be ruled out. The buffer then stays as it is
  // until the program ends.
  static void Retire(std::unique_ptr<TransferBuffer> buffer);

 private:
  // Keeps the buffer until the program ends, with whatever is left of its
  // registration.
  static void Abandon(std::unique_ptr<TransferBuffer> buffer) noexcept;

  Mapping memory_;
  // Below the memory, so that it ends first.
  std::unique_ptr<RdmaBuffer> registration_;
  // For the list of Abandon().
  TransferBuffer* next_abandoned_ = nullptr;
};

}  // namespace verbs3

#endif  // VERBS3_BUFFER_H_
