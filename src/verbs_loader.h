// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// libibverbs and libmlx5 have to match the user's system, and they may be
// missing. So verbs3 isn't linked to them but loads them when it needs RDMA.
// Without them it still starts, can use TCP, and can say which package to
// install.
#ifndef VERBS3_VERBS_LOADER_H_
#define VERBS3_VERBS_LOADER_H_

#include <infiniband/mlx5dv.h>
#include <infiniband/verbs.h>

namespace verbs3 {

// All functions of these libraries that verbs3 calls. The names are those of
// the libraries without "ibv_" and "mlx5dv_", because verbs.h has macros for
// some of the full ones.
struct VerbsFunctions {
  decltype(&ibv_get_device_list) get_device_list;
  decltype(&ibv_free_device_list) free_device_list;
  decltype(&ibv_get_device_name) get_device_name;
  decltype(&ibv_open_device) open_device;
  decltype(&ibv_close_device) close_device;
  // Knows only the older fields of ibv_port_attr. The first one that it doesn't
  // fill is port_cap_flags2.
  decltype(&ibv_query_port) query_port;
  decltype(&ibv_query_gid) query_gid;
  decltype(&ibv_alloc_pd) alloc_pd;
  decltype(&ibv_dealloc_pd) dealloc_pd;
  decltype(&ibv_create_cq) create_cq;
  decltype(&ibv_destroy_cq) destroy_cq;
  decltype(&ibv_create_srq) create_srq;
  decltype(&ibv_destroy_srq) destroy_srq;
  decltype(&ibv_modify_qp) modify_qp;
  decltype(&ibv_destroy_qp) destroy_qp;
  decltype(&ibv_reg_mr) reg_mr;
  decltype(&ibv_dereg_mr) dereg_mr;

  decltype(&mlx5dv_is_supported) is_supported;
  decltype(&mlx5dv_create_qp) create_qp;
};

// Returns the functions. The first call loads the libraries, and throws Error
// if one of them or a single function is missing. So whoever could create
// something with these functions can also release it. Later calls can't fail.
const VerbsFunctions& Verbs();

}  // namespace verbs3

#endif  // VERBS3_VERBS_LOADER_H_
