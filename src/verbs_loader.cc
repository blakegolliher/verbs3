// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "verbs_loader.h"

#include <dlfcn.h>
#include <infiniband/mlx5dv.h>
#include <infiniband/verbs.h>

#include <string>

#include "util.h"

namespace verbs3 {
namespace {

// A library that stays loaded until the program ends.
class Library {
 public:
  // Throws Error if there is no such library.
  explicit Library(const char* name)
      : name_(name), handle_(dlopen(name, RTLD_NOW | RTLD_GLOBAL)) {
    if (handle_ == nullptr) {
      throw Error(
          std::string("the RDMA libraries are not installed (") + dlerror() +
          ").\nRed Hat, Rocky, Alma:  dnf install rdma-core libibverbs\n"
          "Ubuntu, Debian:        apt install ibverbs-providers");
    }
  }

  Library(const Library&) = delete;
  Library& operator=(const Library&) = delete;

  // Returns the function with this name and type. Throws Error if the library
  // doesn't have it.
  template <typename Function>
  Function* Find(const char* name) const {
    void* const address = dlsym(handle_, name);
    if (address == nullptr) {
      throw Error(name_ + " is too old: it has no " + name);
    }
    return reinterpret_cast<Function*>(address);
  }

 private:
  const std::string name_;
  void* const handle_;
};

// Loads the libraries and looks up the functions. Throws Error.
VerbsFunctions Load() {
  const Library verbs("libibverbs.so.1");
  const Library mlx5("libmlx5.so.1");
  return {
      .get_device_list =
          verbs.Find<decltype(ibv_get_device_list)>("ibv_get_device_list"),
      .free_device_list =
          verbs.Find<decltype(ibv_free_device_list)>("ibv_free_device_list"),
      .get_device_name =
          verbs.Find<decltype(ibv_get_device_name)>("ibv_get_device_name"),
      .open_device = verbs.Find<decltype(ibv_open_device)>("ibv_open_device"),
      .close_device =
          verbs.Find<decltype(ibv_close_device)>("ibv_close_device"),
      .query_port = verbs.Find<decltype(ibv_query_port)>("ibv_query_port"),
      .query_gid = verbs.Find<decltype(ibv_query_gid)>("ibv_query_gid"),
      .alloc_pd = verbs.Find<decltype(ibv_alloc_pd)>("ibv_alloc_pd"),
      .dealloc_pd = verbs.Find<decltype(ibv_dealloc_pd)>("ibv_dealloc_pd"),
      .create_cq = verbs.Find<decltype(ibv_create_cq)>("ibv_create_cq"),
      .destroy_cq = verbs.Find<decltype(ibv_destroy_cq)>("ibv_destroy_cq"),
      .create_srq = verbs.Find<decltype(ibv_create_srq)>("ibv_create_srq"),
      .destroy_srq = verbs.Find<decltype(ibv_destroy_srq)>("ibv_destroy_srq"),
      .modify_qp = verbs.Find<decltype(ibv_modify_qp)>("ibv_modify_qp"),
      .destroy_qp = verbs.Find<decltype(ibv_destroy_qp)>("ibv_destroy_qp"),
      .reg_mr = verbs.Find<decltype(ibv_reg_mr)>("ibv_reg_mr"),
      .dereg_mr = verbs.Find<decltype(ibv_dereg_mr)>("ibv_dereg_mr"),
      .is_supported =
          mlx5.Find<decltype(mlx5dv_is_supported)>("mlx5dv_is_supported"),
      .create_qp = mlx5.Find<decltype(mlx5dv_create_qp)>("mlx5dv_create_qp"),
  };
}

}  // namespace

const VerbsFunctions& Verbs() {
  static const VerbsFunctions kFunctions = Load();
  return kFunctions;
}

}  // namespace verbs3
