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

// What every command sets up first: configuration, NICs and, unless over TCP,
// RDMA.
struct Session {
  S3Config s3;
  // empty if TCP was asked for and the route uses no RDMA NIC
  std::vector<Nic> nics;
  std::unique_ptr<Rdma> rdma;  // null for TCP

  explicit Session(const Options& opt);  // throws Error
  std::string About() const;             // NICs and RDMA settings, for the user
  // The buffers for this many requests of up to this size, with all that the
  // user chose. Throws Error.
  BufferPlan Plan(const Options& opt, uint64_t request_size,
                  uint64_t requests = UINT64_MAX) const;

 private:
  void ChooseNics(const Options& opt);
};

}  // namespace verbs3

#endif  // VERBS3_SESSION_H_
