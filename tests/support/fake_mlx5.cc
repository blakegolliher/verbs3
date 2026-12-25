// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The stand-in for libmlx5. See fake_verbs.h.
#include <infiniband/mlx5dv.h>
#include <infiniband/verbs.h>

#include <cerrno>
#include <cstdint>

#include "support/fake_verbs.h"

namespace verbs3 {
namespace {

// Returns true if this describes a DC target. It needs a domain and both
// queues, and the masks have to say what is there.
bool DescribesTarget(const ibv_qp_init_attr_ex& attributes,
                     const mlx5dv_qp_init_attr& mlx5_attributes) {
  return attributes.qp_type == IBV_QPT_DRIVER &&
         attributes.comp_mask == IBV_QP_INIT_ATTR_PD &&
         attributes.pd != nullptr && attributes.send_cq != nullptr &&
         attributes.recv_cq != nullptr && attributes.srq != nullptr &&
         mlx5_attributes.comp_mask == MLX5DV_QP_INIT_ATTR_MASK_DC &&
         mlx5_attributes.dc_init_attr.dc_type == MLX5DV_DCTYPE_DCT;
}

}  // namespace
}  // namespace verbs3

extern "C" {

bool mlx5dv_is_supported(ibv_device*) { return verbs3::TheFakeVerbs().is_mlx5; }

ibv_qp* mlx5dv_create_qp(ibv_context*, ibv_qp_init_attr_ex* qp_attr,
                         mlx5dv_qp_init_attr* mlx5_qp_attr) {
  if (verbs3::HasToFail("mlx5dv_create_qp")) {
    return nullptr;
  }
  if (!verbs3::DescribesTarget(*qp_attr, *mlx5_qp_attr)) {
    errno = EINVAL;
    return nullptr;
  }
  verbs3::FakeVerbs& verbs = verbs3::TheFakeVerbs();
  verbs.existing.push_back("ibv_destroy_qp");
  verbs.dc_key =
      static_cast<uint32_t>(mlx5_qp_attr->dc_init_attr.dct_access_key);
  auto* const target = new ibv_qp();
  target->qp_num = verbs3::kFakeTarget;
  return target;
}

}  // extern "C"
