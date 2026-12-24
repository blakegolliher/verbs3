// Copyright 2026 Versity Software
// This file is licensed under the Apache License, Version 2.0
// (the "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// SPDX-FileCopyrightText: 2026 Versity Software
// SPDX-FileCopyrightText: 2026 Blake Golliher (github.com/blakegolliher)
// SPDX-License-Identifier: GPL-3.0-only AND Apache-2.0
//
// Based on cuwrapper/rdma_host_client_wrapper.cpp from versitygw (https://github.com/versity/versitygw,
// commit 2571bb0). MODIFIED for verbs3, December 2026: several NICs and buffers, tokens for any part of a
// buffer, the GID of the route to the server, a configurable traffic class and a longer hop limit. The
// modifications are licensed under the GPL, version 3 only.
//
// The server is the active side: it reads or writes our memory with its own DC initiator. All it needs is
// a passive DC target (DCT) on our NIC, a registered buffer, and a token that says where both are. After
// that the NIC serves the requests without this CPU.
#include "rdma.h"

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <infiniband/mlx5dv.h>
#include <infiniband/verbs.h>

#include "util.h"

namespace {

constexpr int HOP_LIMIT = 64; // works through routers
constexpr int RNR_TIMER = 12; // 0.64 ms. Required, but never used: the server sends nothing that needs a receive.
// Not IBV_ACCESS_RELAXED_ORDERING: the HTTP reply must not become visible before the last bytes of the data.
constexpr int ACCESS = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ;

template<auto Free> struct Deleter {
    template<typename T> void operator()(T* p) const { Free(p); }
};
template<typename T, auto Free> using Owned = std::unique_ptr<T, Deleter<Free>>;

// One NIC with its DC target. Members are destroyed in reverse order, as libibverbs requires.
struct Device {
    std::string name;
    Owned<ibv_context, ibv_close_device> context;
    Owned<ibv_pd, ibv_dealloc_pd> pd;
    Owned<ibv_cq, ibv_destroy_cq> cq;
    Owned<ibv_srq, ibv_destroy_srq> srq;
    Owned<ibv_qp, ibv_destroy_qp> dct;
    ibv_gid gid{};
    uint16_t lid = 0;
    int trafficClass = 0;

    Device(const Nic& nic, const RdmaSettings& settings);
    [[noreturn]] void fail(const std::string& what) const
    {
        throw Error("RDMA NIC " + name + ": " + what + ": " + strerror(errno));
    }
};

Device::Device(const Nic& nic, const RdmaSettings& settings) :
    name(nic.ibdev), trafficClass(nic.trafficClass >= 0 ? nic.trafficClass : std::max(0, settings.trafficClass))
{
    int n = 0;
    Owned<ibv_device*, ibv_free_device_list> list(ibv_get_device_list(&n));
    for(int i = 0; i < n && !context; i++)
        if(name == ibv_get_device_name(list.get()[i]))
            context.reset(ibv_open_device(list.get()[i]));
    if(!context)
        fail("cannot open it");
    if(!mlx5dv_is_supported(context->device))
        throw Error("RDMA NIC " + name + " is not an NVIDIA/Mellanox ConnectX. S3 over RDMA needs one.");

    ibv_port_attr port{};
    if(ibv_query_port(context.get(), nic.port, &port) || ibv_query_gid(context.get(), nic.port, nic.gidIndex, &gid))
        fail("cannot query port " + std::to_string(nic.port));
    lid = port.lid; // 0 with RoCE

    pd.reset(ibv_alloc_pd(context.get()));
    if(!pd)
        fail("cannot allocate a protection domain");
    // A DC target must have both of these, although nothing ever arrives in them.
    cq.reset(ibv_create_cq(context.get(), 1, nullptr, nullptr, 0));
    ibv_srq_init_attr srqAttr{};
    srqAttr.attr.max_wr = srqAttr.attr.max_sge = 1;
    srq.reset(cq ? ibv_create_srq(pd.get(), &srqAttr) : nullptr);
    if(!srq)
        fail("cannot create a queue");

    ibv_qp_init_attr_ex init{};
    init.qp_type = IBV_QPT_DRIVER;
    init.send_cq = init.recv_cq = cq.get();
    init.srq = srq.get();
    init.pd = pd.get();
    init.comp_mask = IBV_QP_INIT_ATTR_PD;
    mlx5dv_qp_init_attr dc{};
    dc.comp_mask = MLX5DV_QP_INIT_ATTR_MASK_DC;
    dc.dc_init_attr.dc_type = MLX5DV_DCTYPE_DCT;
    dc.dc_init_attr.dct_access_key = settings.dcKey;
    dct.reset(mlx5dv_create_qp(context.get(), &init, &dc));
    if(!dct)
        fail("cannot create a DC target (it takes a ConnectX-5 or later)");

    ibv_qp_attr a{};
    a.qp_state = IBV_QPS_INIT;
    a.port_num = uint8_t(nic.port);
    a.qp_access_flags = IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ;
    if((errno = ibv_modify_qp(dct.get(), &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS)))
        fail("cannot initialize the DC target");

    a = {};
    a.qp_state = IBV_QPS_RTR; // the last state that a target needs
    a.path_mtu = std::min(port.active_mtu, IBV_MTU_4096);
    a.min_rnr_timer = RNR_TIMER;
    a.ah_attr.is_global = 1;
    a.ah_attr.port_num = uint8_t(nic.port);
    a.ah_attr.grh.sgid_index = uint8_t(nic.gidIndex);
    a.ah_attr.grh.hop_limit = HOP_LIMIT;
    a.ah_attr.grh.traffic_class = uint8_t(trafficClass);
    if((errno = ibv_modify_qp(dct.get(), &a, IBV_QP_STATE | IBV_QP_MIN_RNR_TIMER | IBV_QP_AV | IBV_QP_PATH_MTU)))
        fail("cannot activate the DC target");
    if(!dct->qp_num) // only known from here on
        throw Error("RDMA NIC " + name + ": the DC target has no number");
}

class VerbsRdma : public Rdma {
public:
    VerbsRdma(const std::vector<Nic>& nics, const RdmaSettings& settings)
    {
        for(const Nic& n : nics)
            devices_.push_back(std::make_unique<Device>(n, settings));
        for(size_t i = 0; i < nics.size(); i++)
        {
            // The driver applies the system's value to all RDMA traffic, whatever a program asks for.
            const int used = devices_[i]->trafficClass, asked = settings.trafficClass;
            const std::string why = nics[i].trafficClass < 0 ? (asked < 0 ? ", the system sets none" : "") :
                ", set by the system" + (asked < 0 || asked == used ? "" : strf(", so --traffic-class %d has no effect", asked));
            about_ += strf("%s%s traffic class %d (DSCP %d%s)", i ? ", " : "", nics[i].ibdev.c_str(), used, used >> 2, why.c_str());
        }
        if(settings.dcKey != DEFAULT_DC_KEY)
            about_ += strf(", DC key 0x%x", settings.dcKey);
    }

    std::unique_ptr<RdmaBuffer> registerBuffer(void* buf, uint64_t size) override;
    std::string describe() const override { return about_; }

private:
    std::vector<std::unique_ptr<Device>> devices_;
    std::string about_;
};

class VerbsBuffer : public RdmaBuffer {
public:
    VerbsBuffer(const std::vector<std::unique_ptr<Device>>& devices, void* buf, uint64_t size) :
        devices_(devices), addr_(uint64_t(buf)), size_(size)
    {
        for(const auto& d : devices) {
            keys_.emplace_back((ibv_reg_mr)(d->pd.get(), buf, size, ACCESS)); // () avoids the macro
            if(!keys_.back())
                d->fail("could not register a " + humanBytes(size) + " buffer" +
                    (errno == ENOMEM ? " (is `ulimit -l` too low?)" : ""));
        }
    }

    // No lock and no system call: a token is only a description.
    std::string token(uint64_t offset, uint64_t size, size_t nic) override
    {
        if(!size || size > MAX_TOKEN_BYTES || offset > size_ || size > size_ - offset)
            throw Error("internal error: a token must stay within its buffer");
        const Device& d = *devices_.at(nic);
        return formatToken(addr_ + offset, uint32_t(size), keys_[nic]->rkey, d.lid, d.dct->qp_num, d.gid.raw);
    }

private:
    const std::vector<std::unique_ptr<Device>>& devices_;
    const uint64_t addr_, size_;
    std::vector<Owned<ibv_mr, ibv_dereg_mr>> keys_;
};

std::unique_ptr<RdmaBuffer> VerbsRdma::registerBuffer(void* buf, uint64_t size)
{
    return std::make_unique<VerbsBuffer>(devices_, buf, size);
}

} // namespace

std::unique_ptr<Rdma> openRdma(const std::vector<Nic>& nics, const RdmaSettings& settings)
{
    return std::make_unique<VerbsRdma>(nics, settings);
}
