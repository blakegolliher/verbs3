// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_SESSION_H_
#define VERBS3_SESSION_H_

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "nic.h"
#include "options.h"
#include "plan.h"
#include "rdma.h"
#include "s3_config.h"

namespace verbs3 {

// What every command sets up first: the configuration, the NICs and, unless
// everything goes over TCP, RDMA.
class Session {
 public:
  // Takes these steps, in this order. Throws Error.
  // 1. Loads the configuration, and looks up the addresses of the servers.
  // 2. For RDMA, makes sure that its libraries are there. Without them, there
  //    may be no NIC to find either, and then this is the better message.
  // 3. Chooses the NICs, and gives every path its NIC and its local address.
  // 4. Moves the calling thread close to them, see StayCloseTo(). This is
  //    before any other thread starts or anything touches a buffer.
  // 5. For RDMA, opens the NICs.
  explicit Session(const Options& options);
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  const Options& options() const { return options_; }
  const S3Config& s3() const { return s3_; }
  // Empty if TCP was asked for and the route uses no RDMA NIC. Otherwise
  // Path::nic is an index of this.
  const std::vector<Nic>& nics() const { return nics_; }
  // Returns null for TCP.
  Rdma* rdma() const { return rdma_.get(); }

  // Returns the NICs and the RDMA settings, for the user.
  std::string About() const;
  // Returns the buffers for this many requests of up to this size, with all
  // that the user chose. Throws Error.
  BufferPlan Plan(uint64_t request_size, uint64_t requests = UINT64_MAX) const;

 private:
  // Fills in nics_, Path::nic and Path::source. Throws Error.
  void ChooseNics();
  // Does the same, but goes on without NICs if TCP doesn't need them.
  void ChooseNicsIfPossible();

  const Options options_;
  S3Config s3_;
  std::vector<Nic> nics_;
  std::unique_ptr<Rdma> rdma_;
};

}  // namespace verbs3

#endif  // VERBS3_SESSION_H_
