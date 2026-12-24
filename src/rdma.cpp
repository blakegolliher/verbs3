// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The RDMA side of the client. It is passive: every NIC gets a DC target, through which the server reads and writes
// the registered memory by itself. Nothing is sent, received or polled for here.
#include "rdma.h"

#include <algorithm>
#include <cerrno>
#include <system_error>
#include <utility>

#include <infiniband/mlx5dv.h>
#include <infiniband/verbs.h>

#include "util.h"

namespace {

// Owns an object of the library. The result of the release function is ignored, as nothing could be done about it.
template <auto release>
struct Releaser {
    void operator()(auto* object) const { release(object); }
};
template <class T, auto release>
using Owned = std::unique_ptr<T, Releaser<release>>;

Error nicError(const Nic& nic, const std::string& what, int err = 0)
{
    return Error("RDMA NIC " + nic.ibdev + ": " + what + (err ? ": " + std::generic_category().message(err) : ""));
}

// Calls a function that returns a null pointer on failure. Most man pages don't promise that it sets errno then.
// So clear it: no reason is better than that of something else.
auto* require(const Nic& nic, const std::string& failure, auto function)
{
    errno = 0;
    auto* result = function();
    if(!result)
        throw nicError(nic, failure, errno);
    return result;
}

ibv_context* openDevice(const Nic& nic)
{
    int count = 0;
    const Owned<ibv_device*, ibv_free_device_list> list(
        require(nic, "could not list the RDMA devices", [&] { return ibv_get_device_list(&count); }));
    ibv_device** end = list.get() + count;
    ibv_device** device = std::find_if(list.get(), end, [&](auto* d) { return nic.ibdev == ibv_get_device_name(d); });
    if(device == end)
        throw nicError(nic, "there is no such RDMA device");
    if(!mlx5dv_is_supported(*device))
        throw nicError(nic, "not supported by mlx5. S3 over RDMA takes an NVIDIA/Mellanox ConnectX");
    return require(nic, "could not open the device", [&] { return ibv_open_device(*device); });
}

struct Device {
    Device(const Nic& nic, const RdmaSettings& settings);

    Nic nic;
    int trafficClass;
    uint16_t lid = 0;
    ibv_gid gid{};
    // Each of these uses earlier ones, and they are released in reverse order
    Owned<ibv_context, ibv_close_device> context;
    Owned<ibv_pd, ibv_dealloc_pd> pd;
    Owned<ibv_cq, ibv_destroy_cq> cq;
    Owned<ibv_srq, ibv_destroy_srq> srq;
    Owned<ibv_qp, ibv_destroy_qp> target;
};

Device::Device(const Nic& n, const RdmaSettings& settings)
    : nic(n), trafficClass(n.trafficClass >= 0 ? n.trafficClass : std::max(settings.trafficClass, 0)),
      context(openDevice(n))
{
    const uint8_t portNumber = uint8_t(nic.port);
    ibv_port_attr port{};
    if(const int err = ibv_query_port(context.get(), portNumber, &port))
        throw nicError(nic, strFormat("could not query port %d", nic.port), err);
    lid = port.lid;
    errno = 0;
    // An unused entry of the table can be read, it is all zeros
    if(ibv_query_gid(context.get(), portNumber, nic.gidIndex, &gid) != 0 || gid.global.interface_id == 0)
        throw nicError(nic, strFormat("there is no GID %d on port %d", nic.gidIndex, nic.port), errno);
    // The server's RDMA goes to the GID, and our HTTP requests come from the address. Both have to be the same NIC.
    if(!std::equal(std::begin(gid.raw), std::end(gid.raw), gidOf(nic.ipv4).begin()))
        throw nicError(nic, strFormat("GID %d on port %d is no longer that of ", nic.gidIndex, nic.port) + nic.ipv4);

    // The target needs both queues to exist, but RDMA reads and writes don't use them. So they are minimal.
    pd.reset(require(nic, "could not allocate a protection domain", [&] { return ibv_alloc_pd(context.get()); }));
    cq.reset(require(nic, "could not create a completion queue",
                     [&] { return ibv_create_cq(context.get(), 1, nullptr, nullptr, 0); }));
    ibv_srq_init_attr srqAttr{};
    srqAttr.attr.max_wr = 1;
    srqAttr.attr.max_sge = 1;
    srq.reset(require(nic, "could not create a receive queue", [&] { return ibv_create_srq(pd.get(), &srqAttr); }));

    ibv_qp_init_attr_ex qpAttr{};
    qpAttr.qp_type = IBV_QPT_DRIVER;
    qpAttr.comp_mask = IBV_QP_INIT_ATTR_PD;
    qpAttr.pd = pd.get();
    qpAttr.send_cq = cq.get();
    qpAttr.recv_cq = cq.get();
    qpAttr.srq = srq.get();
    mlx5dv_qp_init_attr dcAttr{};
    dcAttr.comp_mask = MLX5DV_QP_INIT_ATTR_MASK_DC;
    dcAttr.dc_init_attr.dc_type = MLX5DV_DCTYPE_DCT;
    dcAttr.dc_init_attr.dct_access_key = settings.dcKey;
    const std::string hint = " a DC target, which takes a ConnectX-5 or later";
    target.reset(require(nic, "could not create" + hint,
                         [&] { return mlx5dv_create_qp(context.get(), &qpAttr, &dcAttr); }));

    // The steps are those of an RC queue pair, without what describes its only peer: a DC target serves any.
    // Each step looks at the attributes in its mask only.
    ibv_qp_attr attr{};
    attr.port_num = portNumber;
    attr.qp_access_flags = IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE;
    attr.path_mtu = std::min(port.active_mtu, IBV_MTU_4096);
    attr.ah_attr.is_global = 1;
    attr.ah_attr.port_num = portNumber;
    attr.ah_attr.grh.sgid_index = uint8_t(nic.gidIndex);
    attr.ah_attr.grh.hop_limit = 64;
    attr.ah_attr.grh.traffic_class = uint8_t(trafficClass);
    const std::pair<ibv_qp_state, int> steps[] = {
        {IBV_QPS_INIT, IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS},
        {IBV_QPS_RTR, IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_MIN_RNR_TIMER}, // the NIC assigns the number here
    };
    for(const auto& [state, mask] : steps) {
        attr.qp_state = state;
        if(const int err = ibv_modify_qp(target.get(), &attr, IBV_QP_STATE | mask))
            throw nicError(nic, "could not activate" + hint, err);
    }
}

class Buffer : public RdmaBuffer {
public:
    Buffer(const std::vector<Device>& devices, void* buf, uint64_t size)
        : devices(devices), addr(uintptr_t(buf)), size(size)
    {
        // Without IBV_ACCESS_RELAXED_ORDERING: the HTTP reply must not overtake the end of the data
        const int access = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE;
        for(const Device& d : devices) {
            errno = 0;
            Owned<ibv_mr, ibv_dereg_mr> region((ibv_reg_mr)(d.pd.get(), buf, size, access)); // (): not the macro
            const int err = errno;
            const char* hint = err == ENOMEM ? " (is the limit for locked memory too low? See ulimit -l)" : "";
            if(!region)
                throw nicError(d.nic, "could not register a " + humanBytes(size) + " buffer" + hint, err);
            regions.push_back(std::move(region));
        }
    }

    std::string token(uint64_t offset, uint64_t length, size_t nic) override
    {
        if(nic >= regions.size() || length == 0 || length > MAX_TOKEN_BYTES || offset > size || length > size - offset)
            throw Error(strFormat("no RDMA token for %llu bytes at %llu of a %llu byte buffer through NIC %zu",
                             (unsigned long long)length, (unsigned long long)offset, (unsigned long long)size, nic));
        const Device& d = devices[nic];
        return formatToken(addr + offset, uint32_t(length), regions[nic]->rkey, d.lid, d.target->qp_num, d.gid.raw);
    }

    void revoke() override
    {
        for(; !regions.empty(); regions.pop_back()) {
            const int err = ibv_dereg_mr(regions.back().get());
            if(err)
                throw nicError(devices[regions.size() - 1].nic, "could not end the access to a buffer", err);
            (void)regions.back().release(); // it doesn't exist any more
        }
    }

private:
    const std::vector<Device>& devices; // of the Rdma object, which lives longer
    const uint64_t addr, size;
    std::vector<Owned<ibv_mr, ibv_dereg_mr>> regions; // one per device, none after revoke()
};

class Client : public Rdma {
public:
    Client(const std::vector<Nic>& nics, const RdmaSettings& settings) : settings(settings)
    {
        for(const Nic& nic : nics)
            devices.emplace_back(nic, settings);
    }

    std::unique_ptr<RdmaBuffer> registerBuffer(void* buf, uint64_t size) override
    {
        return std::make_unique<Buffer>(devices, buf, size);
    }

    std::string describe() const override
    {
        std::string text;
        for(const Device& d : devices) {
            std::string why;
            if(d.nic.trafficClass >= 0) {
                why = ", set by the system";
                if(settings.trafficClass >= 0 && settings.trafficClass != d.trafficClass)
                    why += strFormat(", so --traffic-class %d has no effect", settings.trafficClass);
            } else if(settings.trafficClass < 0) {
                why = ", the system sets none";
            }
            text += strFormat("%s%s traffic class %d (DSCP %d%s)", text.empty() ? "" : ", ", d.nic.ibdev.c_str(),
                         d.trafficClass, d.trafficClass / 4, why.c_str());
        }
        return settings.dcKey == DEFAULT_DC_KEY ? text : text + strFormat(", DC key 0x%x", settings.dcKey);
    }

private:
    const RdmaSettings settings;
    std::vector<Device> devices;
};

} // namespace

std::unique_ptr<Rdma> openRdma(const std::vector<Nic>& nics, const RdmaSettings& settings)
{
    return std::make_unique<Client>(nics, settings);
}
