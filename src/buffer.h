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

namespace verbs3 {

inline constexpr size_t kHugePage = 2 * 1024 * 1024;

// Zeroed memory of its own, of huge pages if there are any. The size must be a
// multiple of kHugePage.
class Mapping {
 public:
  explicit Mapping(size_t size);  // throws Error
  ~Mapping();
  Mapping(const Mapping&) = delete;
  Mapping& operator=(const Mapping&) = delete;

  char* data() const { return start_; }
  size_t size() const { return length_; }
  bool HasHugePages() const { return huge_; }

  // Gives the memory back but keeps the addresses until the program ends:
  // nothing else gets them, and every access fails. Throws Error if that isn't
  // possible, and changes nothing then.
  void ReserveAddresses();

 private:
  char* start_ = nullptr;  // null: only the addresses are left, or nothing
  const size_t length_;
  bool huge_ = true;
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
  // null: only for HTTP. Throws Error.
  TransferBuffer(size_t size, Rdma* rdma);

  // How much of a buffer each NIC registers: all of it, or as much as a token
  // can describe
  static size_t RegisteredBytes(size_t size) {
    return std::min<size_t>(size, kMaxTokenBytes);
  }

  char* data() const { return memory_.data(); }
  bool HasHugePages() const { return memory_.HasHugePages(); }
  std::string Token(size_t size, size_t nic) const {
    return registration_->Token(0, size, nic);
  }

  // Throws Error if a late access can't be ruled out. The buffer then stays as
  // it is until the program ends.
  static void Retire(std::unique_ptr<TransferBuffer> buffer);

 private:
  static void Abandon(std::unique_ptr<TransferBuffer> buffer) noexcept;

  Mapping memory_;
  // below the memory, so that it ends first
  std::unique_ptr<RdmaBuffer> registration_;
  TransferBuffer* next_abandoned_ = nullptr;
};

}  // namespace verbs3

#endif  // VERBS3_BUFFER_H_
