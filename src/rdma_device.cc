// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "rdma_device.h"

#include <infiniband/mlx5dv.h>
#include <infiniband/verbs.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <string>
#include <system_error>

#include "nic.h"
#include "protocol.h"
#include "rdma.h"
#include "util.h"
#include "verbs_loader.h"

namespace verbs3 {
namespace {

// Calls a function that returns a pointer, and returns that. Throws Error if it
// is null. Most man pages don't promise that errno is set then. So this clears
// it first: no reason is better than that of something else.
template <typename Function>
auto Require(const Nic& nic, const std::string& failure, Function function) {
  errno = 0;
  const auto result = function();
  if (result == nullptr) {
    throw NicError(nic, failure, errno);
  }
  return result;
}

// ---- Asking the NIC ---------------------------------------------------------

// Opens the RDMA device with the name of this NIC. Throws Error.
Context OpenDevice(const Nic& nic) {
  int count = 0;
  const Owned<ibv_device*, &VerbsFunctions::free_device_list> list(
      Require(nic, "could not list the RDMA devices",
              [&] { return Verbs().get_device_list(&count); }));
  ibv_device** const end = list.get() + count;
  ibv_device** const device =
      std::find_if(list.get(), end, [&](ibv_device* candidate) {
        return nic.ibdev == Verbs().get_device_name(candidate);
      });
  if (device == end) {
    throw NicError(nic, "there is no such RDMA device");
  }
  if (!Verbs().is_supported(*device)) {
    throw NicError(nic,
                   "not supported by mlx5. S3 over RDMA needs an "
                   "NVIDIA/Mellanox ConnectX");
  }
  return Context(Require(nic, "could not open the device",
                         [&] { return Verbs().open_device(*device); }));
}

// Returns what the NIC says about its port. Throws Error.
ibv_port_attr QueryPort(const Nic& nic, ibv_context* context) {
  ibv_port_attr port = {};
  const int error =
      Verbs().query_port(context, static_cast<uint8_t>(nic.port),
                         reinterpret_cast<_compat_ibv_port_attr*>(&port));
  if (error != 0) {
    throw NicError(nic, StrFormat("could not query port %d", nic.port), error);
  }
  return port;
}

// Returns the GID of this NIC. The server's RDMA goes to the GID, and our HTTP
// requests come from the address. Both have to be the same NIC, so this throws
// Error if they no longer are.
std::array<uint8_t, 16> QueryGid(const Nic& nic, ibv_context* context) {
  ibv_gid entry = {};
  errno = 0;
  const int status = Verbs().query_gid(context, static_cast<uint8_t>(nic.port),
                                       nic.gid_index, &entry);
  const int error = errno;
  // An unused entry of the table can be read, and is all zeros.
  if (status != 0 || entry.global.interface_id == 0) {
    throw NicError(
        nic,
        StrFormat("there is no GID %d on port %d", nic.gid_index, nic.port),
        error);
  }
  const std::array<uint8_t, 16> gid = std::to_array(entry.raw);
  if (gid != GidOf(nic.ipv4)) {
    throw NicError(nic, StrFormat("GID %d on port %d is no longer that of %s",
                                  nic.gid_index, nic.port, nic.ipv4.c_str()));
  }
  return gid;
}

// ---- The DC target ----------------------------------------------------------

// The end of the error messages.
constexpr char kTargetText[] = "a DC target, which needs a ConnectX-5 or later";

// The most routers between the server and us. It is the usual start value of
// IP.
constexpr uint8_t kHopLimit = 64;

// Creates a DC target that doesn't accept requests yet. Throws Error.
QueuePair CreateTarget(const Nic& nic, ibv_context* context, ibv_pd* domain,
                       ibv_cq* completion_queue, ibv_srq* receive_queue,
                       uint32_t dc_key) {
  ibv_qp_init_attr_ex attributes = {};
  attributes.qp_type = IBV_QPT_DRIVER;
  attributes.comp_mask = IBV_QP_INIT_ATTR_PD;
  attributes.pd = domain;
  attributes.send_cq = completion_queue;
  attributes.recv_cq = completion_queue;
  attributes.srq = receive_queue;
  mlx5dv_qp_init_attr dc_attributes = {};
  dc_attributes.comp_mask = MLX5DV_QP_INIT_ATTR_MASK_DC;
  dc_attributes.dc_init_attr.dc_type = MLX5DV_DCTYPE_DCT;
  dc_attributes.dc_init_attr.dct_access_key = dc_key;
  return QueuePair(Require(
      nic, std::string("could not create ") + kTargetText,
      [&] { return Verbs().create_qp(context, &attributes, &dc_attributes); }));
}

// Makes the target accept requests. The steps are those of an RC queue pair,
// without what describes its only peer: a DC target serves any. Each step looks
// only at the attributes in its mask. Throws Error.
void ActivateTarget(const Nic& nic, ibv_qp* target, ibv_mtu port_mtu,
                    int traffic_class) {
  ibv_qp_attr attributes = {};
  attributes.port_num = static_cast<uint8_t>(nic.port);
  attributes.qp_access_flags = IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE;
  attributes.path_mtu = std::min(port_mtu, IBV_MTU_4096);
  attributes.ah_attr.is_global = 1;
  attributes.ah_attr.port_num = static_cast<uint8_t>(nic.port);
  attributes.ah_attr.grh.sgid_index = static_cast<uint8_t>(nic.gid_index);
  attributes.ah_attr.grh.hop_limit = kHopLimit;
  attributes.ah_attr.grh.traffic_class = static_cast<uint8_t>(traffic_class);

  struct Step {
    ibv_qp_state state;
    int mask;
  };
  constexpr Step kSteps[] = {
      {IBV_QPS_INIT, IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS},
      // The NIC assigns the number here.
      {IBV_QPS_RTR, IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_MIN_RNR_TIMER},
  };
  for (const Step& step : kSteps) {
    attributes.qp_state = step.state;
    const int error =
        Verbs().modify_qp(target, &attributes, IBV_QP_STATE | step.mask);
    if (error != 0) {
      throw NicError(nic, std::string("could not activate ") + kTargetText,
                     error);
    }
  }
}

}  // namespace

Error NicError(const Nic& nic, const std::string& what, int error) {
  return Error(
      "RDMA NIC " + nic.ibdev + ": " + what +
      (error == 0 ? "" : ": " + std::generic_category().message(error)));
}

// ---- One NIC ----------------------------------------------------------------

RdmaDevice::RdmaDevice(const Nic& nic, const RdmaSettings& settings)
    : nic_(nic),
      traffic_class_(
          nic.traffic_class.value_or(settings.traffic_class.value_or(0))),
      context_(OpenDevice(nic)) {
  const ibv_port_attr port = QueryPort(nic, context_.get());
  mtu_ = 128 << port.active_mtu;  // IBV_MTU_256 is 1.
  lid_ = port.lid;
  gid_ = QueryGid(nic, context_.get());
  domain_.reset(Require(nic, "could not allocate a protection domain",
                        [&] { return Verbs().alloc_pd(context_.get()); }));

  // The target needs both queues to exist, but RDMA reads and writes don't use
  // them. So they are minimal.
  completion_queue_.reset(
      Require(nic, "could not create a completion queue", [&] {
        return Verbs().create_cq(context_.get(), /*cqe=*/1,
                                 /*cq_context=*/nullptr, /*channel=*/nullptr,
                                 /*comp_vector=*/0);
      }));
  ibv_srq_init_attr queue_attributes = {};
  queue_attributes.attr.max_wr = 1;
  queue_attributes.attr.max_sge = 1;
  receive_queue_.reset(Require(nic, "could not create a receive queue", [&] {
    return Verbs().create_srq(domain_.get(), &queue_attributes);
  }));

  target_ =
      CreateTarget(nic, context_.get(), domain_.get(), completion_queue_.get(),
                   receive_queue_.get(), settings.dc_key);
  ActivateTarget(nic, target_.get(), port.active_mtu, traffic_class_);
}

Region RdmaDevice::Register(void* data, uint64_t size) const {
  // Without IBV_ACCESS_RELAXED_ORDERING, because the HTTP reply must not
  // overtake the end of the data.
  constexpr int kAccess =
      IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE;
  errno = 0;
  Region region(Verbs().reg_mr(domain_.get(), data, size, kAccess));
  const int error = errno;
  if (!region) {
    const std::string hint =
        error == ENOMEM
            ? " (is the limit for locked memory too low? See ulimit -l)"
            : "";
    throw NicError(
        nic_, "could not register a " + HumanBytes(size) + " buffer" + hint,
        error);
  }
  return region;
}

std::string RdmaDevice::TokenFor(const ibv_mr& region, uint64_t address,
                                 uint32_t size) const {
  TokenInfo token;
  token.address = address;
  token.size = size;
  token.rkey = region.rkey;
  token.lid = lid_;
  token.dct_number = target_->qp_num;
  token.gid = gid_;
  return FormatToken(token);
}

}  // namespace verbs3
