// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "slot_buffer.h"

#include <cstddef>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

#include "arrival.h"
#include "buffer.h"
#include "protocol.h"
#include "s3_message.h"
#include "source.h"
#include "util.h"

namespace verbs3 {

void SlotBuffer::Allocate() {
  if (!buffer_) {
    buffer_ = std::make_unique<TransferBuffer>(size_, rdma_);
  }
}

Payload SlotBuffer::PayloadFor(const Task& task, Transport transport,
                               size_t nic_index) {
  if (task.direction == Direction::kNone) {
    return NoPayload{};
  }
  // There is nothing to move in an empty object.
  if (transport == Transport::kRdma && task.size > 0) {
    if (task.direction == Direction::kDownload) {
      stamp_seed_ = StampBuffer(data(), task.size);
    }
    return RdmaTransfer{buffer_->Token(task.size, nic_index), task.size};
  }
  if (task.direction == Direction::kUpload) {
    return HttpUpload{data(), task.size};
  }
  return HttpDownload{data(), task.size};
}

std::string SlotBuffer::MissingDataProblem(size_t size) const {
  const size_t unchanged = UnchangedStamps(data(), size, stamp_seed_);
  if (unchanged == 0) {
    return "";
  }
  if (size < kStampSize) {  // Then the data can be equal to it by chance.
    return "these few bytes can't be told apart from missing data";
  }
  return StrFormat(
      "the server reported success, but data seems to be missing: %zu stamps "
      "in the buffer are still there",
      unchanged);
}

void SlotBuffer::RetireIfExposed() {
  if (exposed_) {
    exposed_ = false;
    TransferBuffer::Retire(std::move(buffer_));
  }
}

void SlotBuffer::ReplaceIfExposed(size_t kept_bytes) {
  if (!exposed_) {
    return;
  }
  // The old registration still exists while the new one is made, so the NIC
  // can't give both the same key.
  auto fresh = std::make_unique<TransferBuffer>(size_, rdma_);
  std::memcpy(fresh->data(), data(), kept_bytes);
  RetireIfExposed();
  buffer_ = std::move(fresh);
}

}  // namespace verbs3
