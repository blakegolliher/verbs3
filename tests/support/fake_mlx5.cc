// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The stand-in for libmlx5. See fake_verbs.h.
#include <infiniband/mlx5dv.h>
#include <infiniband/verbs.h>

#include <cstdint>

#include "support/fake_verbs.h"

extern "C" {

bool mlx5dv_is_supported(ibv_device*) { return verbs3::TheFakeVerbs().is_mlx5; }

ibv_qp* mlx5dv_create_qp(ibv_context*, ibv_qp_init_attr_ex*,
                         mlx5dv_qp_init_attr* mlx5_qp_attr) {
  if (verbs3::HasToFail("mlx5dv_create_qp")) {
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
