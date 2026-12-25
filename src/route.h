// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Which NIC serves which connection.
//
// A connection uses the same NIC for its HTTP requests and for RDMA. That
// matters for safety: within one NIC, the HTTP reply can't become visible in
// memory before the RDMA data that came before it. Between two NICs, nothing
// guarantees that order. So every connection is bound to the IP address of its
// NIC, and S3Conn checks that it really has it.
//
// That is an address and not a cable. The routing policy of the system can send
// packets with this address out through another port, and a bond decides by
// itself which of its ports it uses. No program can see that from here.
#ifndef VERBS3_ROUTE_H_
#define VERBS3_ROUTE_H_

#include <functional>
#include <string>
#include <vector>

#include "nic.h"
#include "s3_config.h"

namespace verbs3 {

// The NICs of a comma-separated list of names ("mlx5_1") and IPv4 addresses.
// Throws Error if one of them is unknown, if it could mean more than one
// address, or if two of them are the same.
std::vector<Nic> NicsNamed(const std::string& list,
                           const std::vector<Nic>& available);

// Every server through every NIC. Any number of connections that take these
// paths in order is spread evenly.
std::vector<Path> PathsThrough(const std::vector<Nic>& nics,
                               const std::vector<Path>& servers);

// The NICs that the system uses to reach the servers. Assigns them to the
// paths. `local_address` returns the address that it would use for a server,
// see LocalAddressFor(). Throws Error and changes nothing if that isn't always
// an RDMA NIC.
std::vector<Nic> FollowRoutes(
    std::vector<Path>& servers, const std::vector<Nic>& available,
    const std::function<std::string(const std::string&)>& local_address);

}  // namespace verbs3

#endif  // VERBS3_ROUTE_H_
