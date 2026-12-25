// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The stand-in for libibverbs. See fake_verbs.h.
#include <arpa/inet.h>
#include <infiniband/verbs.h>
#include <sys/socket.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>

#include "support/fake_verbs.h"

namespace verbs3 {
namespace {

// The only device. It stands for a NIC, and nobody looks into it.
ibv_device device;

// Creates something that `release` has to release later. Returns null if
// `create` has to fail.
template <typename T>
T* Create(const std::string& create, const std::string& release) {
  if (HasToFail(create)) {
    return nullptr;
  }
  TheFakeVerbs().existing.push_back(release);
  return new T();
}

// Releases the newest object of its kind. Returns 0 or an error.
template <typename T>
int Release(T* object, const std::string& release) {
  FakeVerbs& verbs = TheFakeVerbs();
  if (HasToFail(release)) {
    verbs.unreleased.push_back(static_cast<const void*>(object));
    return errno;
  }
  const auto newest =
      std::find(verbs.existing.rbegin(), verbs.existing.rend(), release);
  if (newest == verbs.existing.rend()) {
    return ENOENT;  // Somebody releases it twice.
  }
  verbs.existing.erase(std::next(newest).base());
  verbs.released.push_back(release);
  delete object;
  return 0;
}

}  // namespace

FakeVerbs& TheFakeVerbs() {
  static FakeVerbs& verbs = *new FakeVerbs();
  return verbs;
}

bool HasToFail(const std::string& function) {
  FakeVerbs& verbs = TheFakeVerbs();
  if (function != verbs.failing_function || verbs.working_calls-- > 0) {
    return false;
  }
  errno = verbs.error;
  return true;
}

}  // namespace verbs3

using verbs3::Create;
using verbs3::HasToFail;
using verbs3::Release;
using verbs3::TheFakeVerbs;

// verbs.h has macros with these names.
#undef ibv_query_port
#undef ibv_reg_mr

// The names of the parameters are those of the library.
extern "C" {

ibv_device** ibv_get_device_list(int* num_devices) {
  *num_devices = 1;
  auto* const list =
      Create<ibv_device*>("ibv_get_device_list", "ibv_free_device_list");
  if (list != nullptr) {
    *list = &verbs3::device;
  }
  return list;
}

void ibv_free_device_list(ibv_device** list) {
  Release(list, "ibv_free_device_list");
}

const char* ibv_get_device_name(ibv_device*) { return "mlx5_0"; }

ibv_context* ibv_open_device(ibv_device*) {
  return Create<ibv_context>("ibv_open_device", "ibv_close_device");
}

int ibv_close_device(ibv_context* context) {
  return Release(context, "ibv_close_device");
}

int ibv_query_port(ibv_context*, uint8_t, _compat_ibv_port_attr* port_attr) {
  if (HasToFail("ibv_query_port")) {
    return errno;
  }
  auto* const port = reinterpret_cast<ibv_port_attr*>(port_attr);
  port->lid = verbs3::kFakeLid;
  port->active_mtu = IBV_MTU_1024;
  return 0;
}

int ibv_query_gid(ibv_context*, uint8_t, int index, ibv_gid* gid) {
  if (HasToFail("ibv_query_gid")) {
    return -1;
  }
  *gid = {};
  if (index == TheFakeVerbs().gid_index) {
    gid->raw[10] = 0xff;
    gid->raw[11] = 0xff;
    inet_pton(AF_INET, TheFakeVerbs().ipv4.c_str(), &gid->raw[12]);
  }
  return 0;
}

ibv_pd* ibv_alloc_pd(ibv_context*) {
  return Create<ibv_pd>("ibv_alloc_pd", "ibv_dealloc_pd");
}

int ibv_dealloc_pd(ibv_pd* pd) { return Release(pd, "ibv_dealloc_pd"); }

ibv_cq* ibv_create_cq(ibv_context*, int, void*, ibv_comp_channel*, int) {
  return Create<ibv_cq>("ibv_create_cq", "ibv_destroy_cq");
}

int ibv_destroy_cq(ibv_cq* cq) { return Release(cq, "ibv_destroy_cq"); }

ibv_srq* ibv_create_srq(ibv_pd*, ibv_srq_init_attr*) {
  return Create<ibv_srq>("ibv_create_srq", "ibv_destroy_srq");
}

int ibv_destroy_srq(ibv_srq* srq) { return Release(srq, "ibv_destroy_srq"); }

int ibv_modify_qp(ibv_qp* qp, ibv_qp_attr* attr, int attr_mask) {
  if (HasToFail("ibv_modify_qp")) {
    return errno;
  }
  // No state can be left out: RESET, INIT, RTR.
  if ((attr_mask & IBV_QP_STATE) == 0 || attr->qp_state != qp->state + 1) {
    return EINVAL;
  }
  qp->state = attr->qp_state;
  TheFakeVerbs().steps.push_back({.attributes = *attr, .mask = attr_mask});
  return 0;
}

int ibv_destroy_qp(ibv_qp* qp) { return Release(qp, "ibv_destroy_qp"); }

ibv_mr* ibv_reg_mr(ibv_pd*, void* addr, size_t length, int access) {
  static uint32_t next_key = verbs3::kFirstFakeKey;
  ibv_mr* const region = Create<ibv_mr>("ibv_reg_mr", "ibv_dereg_mr");
  if (region != nullptr) {
    region->addr = addr;
    region->length = length;
    region->rkey = next_key++;
    TheFakeVerbs().access = access;
  }
  return region;
}

int ibv_dereg_mr(ibv_mr* mr) { return Release(mr, "ibv_dereg_mr"); }

}  // extern "C"
