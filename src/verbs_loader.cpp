// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// libibverbs and libmlx5 have to match the user's system, and they may be
// missing. So verbs3 isn't linked to them. These functions have the same names,
// load the libraries on first use, and pass the call on. Without the libraries
// verbs3 still starts, and can say which package to install.
#include <dlfcn.h>
#include <infiniband/mlx5dv.h>
#include <infiniband/verbs.h>

#include "rdma.h"
#include "util.h"

namespace verbs3 {
namespace {

void* Symbol(const char* library, const char* name) {
  void* lib = dlopen(library, RTLD_NOW | RTLD_GLOBAL);
  if (!lib) {
    throw Error(
        std::string("the RDMA libraries are not installed (") + dlerror() +
        ").\nRed Hat, Rocky, Alma:  dnf install rdma-core libibverbs\nUbuntu, "
        "Debian:        apt install ibverbs-providers");
  }
  void* f = dlsym(lib, name);
  if (!f) {
    throw Error(std::string(library) + " is too old: it has no " + name);
  }
  return f;
}

}  // namespace

void RequireRdmaLibraries() {
  Symbol("libibverbs.so.1", "ibv_open_device");
  Symbol("libmlx5.so.1", "mlx5dv_create_qp");
}

}  // namespace verbs3

#undef ibv_query_port  // verbs.h wraps these two in macros
#undef ibv_reg_mr

#define FORWARD(library, result, name, params, args)                        \
  extern "C" result name params {                                           \
    static const auto f =                                                   \
        reinterpret_cast<result(*) params>(verbs3::Symbol(library, #name)); \
    return f args;                                                          \
  }
#define VERBS(...) FORWARD("libibverbs.so.1", __VA_ARGS__)
#define MLX5(...) FORWARD("libmlx5.so.1", __VA_ARGS__)

VERBS(ibv_device**, ibv_get_device_list, (int* n), (n))
VERBS(void, ibv_free_device_list, (ibv_device * *list), (list))
VERBS(const char*, ibv_get_device_name, (ibv_device * d), (d))
VERBS(ibv_context*, ibv_open_device, (ibv_device * d), (d))
VERBS(int, ibv_close_device, (ibv_context * c), (c))
VERBS(int, ibv_query_port,
      (ibv_context * c, uint8_t port, _compat_ibv_port_attr* a), (c, port, a))
VERBS(int, ibv_query_gid,
      (ibv_context * c, uint8_t port, int index, ibv_gid* gid),
      (c, port, index, gid))
VERBS(ibv_pd*, ibv_alloc_pd, (ibv_context * c), (c))
VERBS(int, ibv_dealloc_pd, (ibv_pd * pd), (pd))
VERBS(ibv_cq*, ibv_create_cq,
      (ibv_context * c, int n, void* user, ibv_comp_channel* ch, int v),
      (c, n, user, ch, v))
VERBS(int, ibv_destroy_cq, (ibv_cq * cq), (cq))
VERBS(ibv_srq*, ibv_create_srq, (ibv_pd * pd, ibv_srq_init_attr* a), (pd, a))
VERBS(int, ibv_destroy_srq, (ibv_srq * srq), (srq))
VERBS(int, ibv_modify_qp, (ibv_qp * qp, ibv_qp_attr* a, int mask),
      (qp, a, mask))
VERBS(int, ibv_destroy_qp, (ibv_qp * qp), (qp))
VERBS(ibv_mr*, ibv_reg_mr, (ibv_pd * pd, void* p, size_t n, int access),
      (pd, p, n, access))
VERBS(int, ibv_dereg_mr, (ibv_mr * mr), (mr))
MLX5(bool, mlx5dv_is_supported, (ibv_device * d), (d))
MLX5(ibv_qp*, mlx5dv_create_qp,
     (ibv_context * c, ibv_qp_init_attr_ex* a, mlx5dv_qp_init_attr* m),
     (c, a, m))
