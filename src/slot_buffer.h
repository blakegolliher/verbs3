// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The buffer of a request slot, and what a server may still do with it.
#ifndef VERBS3_SLOT_BUFFER_H_
#define VERBS3_SLOT_BUFFER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "buffer.h"
#include "protocol.h"
#include "rdma.h"
#include "s3_message.h"
#include "source.h"

namespace verbs3 {

// Holds one buffer that many requests use, one after the other. An RDMA request
// exposes it: from then on the server may read or write it at any time, until
// it says that it is done, or until the buffer is retired (see buffer.h). An
// exposed buffer must never be used for another request.
//
// Belongs to one thread at a time.
class SlotBuffer {
 public:
  // Without `rdma`, which must outlive this, the buffer is only for HTTP.
  // Allocates nothing yet.
  SlotBuffer(size_t size, Rdma* rdma) : size_(size), rdma_(rdma) {}
  SlotBuffer(const SlotBuffer&) = delete;
  SlotBuffer& operator=(const SlotBuffer&) = delete;

  // Makes a buffer if there is none: at first, and after the last one had to be
  // retired. Throws Error.
  void Allocate();

  // Returns null if there is none.
  char* data() const { return buffer_ ? buffer_->data() : nullptr; }
  // Returns the most that a request can move.
  size_t capacity() const { return buffer_ ? size_ : 0; }
  bool HasHugePages() const { return buffer_ && buffer_->HasHugePages(); }

  // Returns what the next request of the task has to carry. For a download by
  // RDMA, it also stamps the buffer, so that MissingDataProblem() can work. The
  // server has to reach the buffer through the NIC with this index. Throws
  // Error if the payload can't be described to the server.
  Payload PayloadFor(const Task& task, Transport transport, size_t nic_index);

  // Notes that a server can have the token of the last payload.
  void Expose() { exposed_ = true; }
  // Notes that the server is done with it.
  void EndExposure() { exposed_ = false; }

  // Returns what speaks against the claim of the server that it wrote `size`
  // bytes by RDMA, or an empty string.
  std::string MissingDataProblem(size_t size) const;

  // Gives up the buffer if it is exposed. Throws Error if the server can still
  // reach the memory, which then stays as it is until the program ends.
  void RetireIfExposed();
  // Does the same, but puts another buffer in its place, with the same first
  // `kept_bytes`. Throws Error if that isn't possible.
  void ReplaceIfExposed(size_t kept_bytes);

 private:
  const size_t size_;
  Rdma* const rdma_;
  std::unique_ptr<TransferBuffer> buffer_;
  bool exposed_ = false;
  // That of the stamps for the last download, see arrival.h.
  uint64_t stamp_seed_ = 0;
};

}  // namespace verbs3

#endif  // VERBS3_SLOT_BUFFER_H_
