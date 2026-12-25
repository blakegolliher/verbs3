// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The RDMA side of the client. It is passive: every NIC gets a DC target,
// through which the server reads and writes the registered memory by itself.
// Nothing is sent, received or polled for here.
#include "rdma.h"

#include <infiniband/mlx5dv.h>
#include <infiniband/verbs.h>

#include <algorithm>
#include <cerrno>
#include <system_error>
#include <utility>

#include "util.h"
#include "verbs_loader.h"

namespace verbs3 {

namespace {

// Releases an object of the library with the function that this member of
// VerbsFunctions points to. The result is ignored, as nothing could be done
// about it.
template <auto VerbsFunctions::* kRelease>
struct Releaser {
  void operator()(auto* object) const noexcept { (Verbs().*kRelease)(object); }
};
template <typename T, auto VerbsFunctions::* kRelease>
using Owned = std::unique_ptr<T, Releaser<kRelease>>;

using Domain = Owned<ibv_pd, &VerbsFunctions::dealloc_pd>;
using CompletionQueue = Owned<ibv_cq, &VerbsFunctions::destroy_cq>;
using ReceiveQueue = Owned<ibv_srq, &VerbsFunctions::destroy_srq>;
using QueuePair = Owned<ibv_qp, &VerbsFunctions::destroy_qp>;
using Region = Owned<ibv_mr, &VerbsFunctions::dereg_mr>;

Error NicError(const Nic& nic, const std::string& what, int err = 0) {
  return Error("RDMA NIC " + nic.ibdev + ": " + what +
               (err ? ": " + std::generic_category().message(err) : ""));
}

// Calls a function that returns a null pointer on failure. Most man pages don't
// promise that it sets errno then. So clear it: no reason is better than that
// of something else.
auto* Require(const Nic& nic, const std::string& failure, auto function) {
  errno = 0;
  auto* result = function();
  if (!result) {
    throw NicError(nic, failure, errno);
  }
  return result;
}

ibv_context* OpenDevice(const Nic& nic) {
  int count = 0;
  const Owned<ibv_device*, &VerbsFunctions::free_device_list> list(
      Require(nic, "could not list the RDMA devices",
              [&] { return Verbs().get_device_list(&count); }));
  ibv_device** end = list.get() + count;
  ibv_device** device = std::find_if(list.get(), end, [&](auto* d) {
    return nic.ibdev == Verbs().get_device_name(d);
  });
  if (device == end) {
    throw NicError(nic, "there is no such RDMA device");
  }
  if (!Verbs().is_supported(*device)) {
    throw NicError(nic,
                   "not supported by mlx5. S3 over RDMA takes an "
                   "NVIDIA/Mellanox ConnectX");
  }
  return Require(nic, "could not open the device",
                 [&] { return Verbs().open_device(*device); });
}

ibv_port_attr QueryPort(const Nic& nic, ibv_context* context) {
  ibv_port_attr port{};
  if (const int err =
          Verbs().query_port(context, static_cast<uint8_t>(nic.port),
                             reinterpret_cast<_compat_ibv_port_attr*>(&port))) {
    throw NicError(nic, StrFormat("could not query port %d", nic.port), err);
  }
  return port;
}

// The server's RDMA goes to the GID, and our HTTP requests come from the
// address. Both have to be the same NIC, so this checks that they still are.
ibv_gid QueryGid(const Nic& nic, ibv_context* context) {
  ibv_gid gid{};
  errno = 0;
  // An unused entry of the table can be read, it is all zeros
  if (Verbs().query_gid(context, static_cast<uint8_t>(nic.port), nic.gid_index,
                        &gid) != 0 ||
      gid.global.interface_id == 0) {
    throw NicError(
        nic,
        StrFormat("there is no GID %d on port %d", nic.gid_index, nic.port),
        errno);
  }
  if (!std::equal(std::begin(gid.raw), std::end(gid.raw),
                  GidOf(nic.ipv4).begin())) {
    throw NicError(nic, StrFormat("GID %d on port %d is no longer that of ",
                                  nic.gid_index, nic.port) +
                            nic.ipv4);
  }
  return gid;
}

constexpr const char* kDcTarget =
    " a DC target, which takes a ConnectX-5 or later";

QueuePair CreateTarget(const Nic& nic, ibv_context* context, ibv_pd* pd,
                       ibv_cq* cq, ibv_srq* srq, uint32_t dc_key) {
  ibv_qp_init_attr_ex attr{};
  attr.qp_type = IBV_QPT_DRIVER;
  attr.comp_mask = IBV_QP_INIT_ATTR_PD;
  attr.pd = pd;
  attr.send_cq = cq;
  attr.recv_cq = cq;
  attr.srq = srq;
  mlx5dv_qp_init_attr dc_attr{};
  dc_attr.comp_mask = MLX5DV_QP_INIT_ATTR_MASK_DC;
  dc_attr.dc_init_attr.dc_type = MLX5DV_DCTYPE_DCT;
  dc_attr.dc_init_attr.dct_access_key = dc_key;
  return QueuePair(
      Require(nic, std::string("could not create") + kDcTarget,
              [&] { return Verbs().create_qp(context, &attr, &dc_attr); }));
}

// The steps are those of an RC queue pair, without what describes its only
// peer: a DC target serves any. Each step looks at the attributes in its mask
// only.
void ActivateTarget(const Nic& nic, ibv_qp* target, ibv_mtu port_mtu,
                    int traffic_class) {
  ibv_qp_attr attr{};
  attr.port_num = static_cast<uint8_t>(nic.port);
  attr.qp_access_flags = IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE;
  attr.path_mtu = std::min(port_mtu, IBV_MTU_4096);
  attr.ah_attr.is_global = 1;
  attr.ah_attr.port_num = static_cast<uint8_t>(nic.port);
  attr.ah_attr.grh.sgid_index = static_cast<uint8_t>(nic.gid_index);
  attr.ah_attr.grh.hop_limit = 64;
  attr.ah_attr.grh.traffic_class = static_cast<uint8_t>(traffic_class);
  const std::pair<ibv_qp_state, int> steps[] = {
      {IBV_QPS_INIT, IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS},
      // the NIC assigns the number here
      {IBV_QPS_RTR, IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_MIN_RNR_TIMER},
  };
  for (const auto& [state, mask] : steps) {
    attr.qp_state = state;
    if (const int err = Verbs().modify_qp(target, &attr, IBV_QP_STATE | mask)) {
      throw NicError(nic, std::string("could not activate") + kDcTarget, err);
    }
  }
}

struct Device {
  Device(const Nic& nic, const RdmaSettings& settings);

  Nic nic;
  int traffic_class;
  int mtu = 0;
  uint16_t lid = 0;
  ibv_gid gid{};
  // Each of these uses earlier ones, and they are released in reverse order
  Owned<ibv_context, &VerbsFunctions::close_device> context;
  Domain pd;
  CompletionQueue cq;
  ReceiveQueue srq;
  QueuePair target;
};

Device::Device(const Nic& n, const RdmaSettings& settings)
    : nic(n),
      traffic_class(
          n.traffic_class.value_or(std::max(settings.traffic_class, 0))),
      context(OpenDevice(n)) {
  const ibv_port_attr port = QueryPort(nic, context.get());
  mtu = 128 << port.active_mtu;  // IBV_MTU_256 is 1.
  lid = port.lid;
  gid = QueryGid(nic, context.get());
  pd.reset(Require(nic, "could not allocate a protection domain",
                   [&] { return Verbs().alloc_pd(context.get()); }));

  // The target needs both queues to exist, but RDMA reads and writes don't use
  // them. So they are minimal.
  cq.reset(Require(nic, "could not create a completion queue", [&] {
    return Verbs().create_cq(context.get(), 1, nullptr, nullptr, 0);
  }));
  ibv_srq_init_attr srq_attr{};
  srq_attr.attr.max_wr = 1;
  srq_attr.attr.max_sge = 1;
  srq.reset(Require(nic, "could not create a receive queue",
                    [&] { return Verbs().create_srq(pd.get(), &srq_attr); }));

  target = CreateTarget(nic, context.get(), pd.get(), cq.get(), srq.get(),
                        settings.dc_key);
  ActivateTarget(nic, target.get(), port.active_mtu, traffic_class);
}

class Buffer : public RdmaBuffer {
 public:
  Buffer(const std::vector<Device>& devices, void* buf, uint64_t size)
      : devices_(devices),
        addr_(reinterpret_cast<uintptr_t>(buf)),
        size_(size) {
    // Without IBV_ACCESS_RELAXED_ORDERING: the HTTP reply must not overtake the
    // end of the data
    const int access = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ |
                       IBV_ACCESS_REMOTE_WRITE;
    for (const Device& d : devices) {
      errno = 0;
      Region region(Verbs().reg_mr(d.pd.get(), buf, size, access));
      const int err = errno;
      const char* hint =
          err == ENOMEM
              ? " (is the limit for locked memory too low? See ulimit -l)"
              : "";
      if (!region) {
        throw NicError(
            d.nic,
            "could not register a " + HumanBytes(size) + " buffer" + hint, err);
      }
      regions_.push_back(std::move(region));
    }
  }

  std::string Token(uint64_t offset, uint64_t length, size_t nic) override {
    if (nic >= regions_.size() || length == 0 || length > kMaxTokenBytes ||
        offset > size_ || length > size_ - offset) {
      throw Error(
          StrFormat("no RDMA token for %llu bytes at %llu of a %llu byte "
                    "buffer through NIC %zu",
                    static_cast<unsigned long long>(length),
                    static_cast<unsigned long long>(offset),
                    static_cast<unsigned long long>(size_), nic));
    }
    const Device& d = devices_[nic];
    return FormatToken(addr_ + offset, static_cast<uint32_t>(length),
                       regions_[nic]->rkey, d.lid, d.target->qp_num, d.gid.raw);
  }

  void Revoke() override {
    for (; !regions_.empty(); regions_.pop_back()) {
      const int err = Verbs().dereg_mr(regions_.back().get());
      if (err) {
        throw NicError(devices_[regions_.size() - 1].nic,
                       "could not end the access to a buffer", err);
      }
      (void)regions_.back().release();  // it doesn't exist any more
    }
  }

 private:
  // of the Rdma object, which lives longer
  const std::vector<Device>& devices_;
  const uint64_t addr_, size_;
  // one per device, none after Revoke()
  std::vector<Region> regions_;
};

class Client : public Rdma {
 public:
  Client(const std::vector<Nic>& nics, const RdmaSettings& settings)
      : settings_(settings) {
    for (const Nic& nic : nics) {
      devices_.emplace_back(nic, settings);
    }
  }

  std::unique_ptr<RdmaBuffer> RegisterBuffer(void* buf,
                                             uint64_t size) override {
    return std::make_unique<Buffer>(devices_, buf, size);
  }

  int Mtu(size_t nic) const override { return devices_.at(nic).mtu; }

  std::string Describe() const override {
    std::string text;
    for (const Device& d : devices_) {
      std::string why;
      if (d.nic.traffic_class) {
        why = ", set by the system";
        if (settings_.traffic_class >= 0 &&
            settings_.traffic_class != d.traffic_class) {
          why += StrFormat(", so --traffic-class %d has no effect",
                           settings_.traffic_class);
        }
      } else if (d.nic.has_unclear_traffic_class) {
        why = ", but the system sets one that isn't clear";
      } else if (settings_.traffic_class < 0) {
        why = ", the system sets none";
      }
      text += StrFormat("%s%s traffic class %d (DSCP %d%s)",
                        text.empty() ? "" : ", ", d.nic.ibdev.c_str(),
                        d.traffic_class, d.traffic_class / 4, why.c_str());
    }
    return settings_.dc_key == kDefaultDcKey
               ? text
               : text + StrFormat(", DC key 0x%x", settings_.dc_key);
  }

 private:
  const RdmaSettings settings_;
  std::vector<Device> devices_;
};

}  // namespace

void RequireRdmaLibraries() { Verbs(); }

std::unique_ptr<Rdma> OpenRdma(const std::vector<Nic>& nics,
                               const RdmaSettings& settings) {
  return std::make_unique<Client>(nics, settings);
}

}  // namespace verbs3
