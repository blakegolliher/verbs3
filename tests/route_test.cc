// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Which NIC serves which connection, and that a connection really uses the
// address of its NIC. The system's NIC tables are files here.
#include "route.h"

#include <dlfcn.h>
#include <sys/socket.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "endpoint.h"
#include "engine.h"
#include "nic.h"
#include "s3_config.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "s3_operations.h"
#include "source.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/fake_system.h"
#include "support/testing.h"
#include "util.h"

namespace {

// Makes bind() claim success without binding anything.
std::atomic<bool> bind_does_nothing{false};

}  // namespace

// Replaces the function of the C library, also for libcurl.
extern "C" int bind(int fd, const sockaddr* addr, socklen_t len) noexcept {
  static const auto kReal =
      reinterpret_cast<int (*)(int, const sockaddr*, socklen_t)>(
          dlsym(RTLD_NEXT, "bind"));
  return bind_does_nothing ? 0 : kReal(fd, addr, len);
}

namespace verbs3 {
namespace {

// Adds two NICs like those of a real host, with the entries that don't count.
void AddTwoNics(FakeSystem& system) {
  constexpr char kZeroGid[] = "0000:0000:0000:0000:0000:0000:0000:0000";
  for (const int nic : {0, 1}) {
    const std::string device = StrFormat("mlx5_%d", nic);
    const std::string netdev = StrFormat("ens%d", nic);
    const std::string address = StrFormat("10.0.%d.7", nic);
    system.AddGid(device, 1, 0, "fe80:0000:0000:0000:0a20:e7ff:fed5:6564",
                  netdev);
    system.AddGid(device, 1, 2, address, netdev, "IB/RoCE v1");
    system.AddGid(device, 1, 3, kZeroGid, netdev);
    system.AddGid(device, 1, 4, address, netdev);
  }
}

// Returns "device/port/index network-device address".
std::string Identity(const Nic& nic) {
  return StrFormat("%s/%d/%d %s %s", nic.ibdev.c_str(), nic.port, nic.gid_index,
                   nic.netdev.c_str(), nic.ipv4.c_str());
}

// ---- Which NICs there are ----

TEST(OnlyRoceV2AddressesCount) {
  FakeSystem system;
  AddTwoNics(system);
  const std::vector<Nic> nics = system.Nics();
  EXPECT_EQ(nics.size(), 2U);
  EXPECT_EQ(Identity(nics.at(0)), "mlx5_0/1/4 ens0 10.0.0.7");
  EXPECT_EQ(Identity(nics.at(1)), "mlx5_1/1/4 ens1 10.0.1.7");
  EXPECT(RoceNics(system.root() + "/nothing-here").empty());
}

TEST(OnePortCanHaveSeveralAddresses) {
  FakeSystem system;
  system.AddGid("mlx5_0", 1, 1, "10.0.0.7", "ens0");
  system.AddGid("mlx5_0", 1, 3, "10.0.9.7", "ens0.9");  // A VLAN.
  system.AddGid("mlx5_0", 1, 5, "10.0.0.7", "ens0");    // The first once more.
  const std::vector<Nic> nics = system.Nics();
  EXPECT_EQ(nics.size(), 2U);
  EXPECT_EQ(Identity(nics.at(0)), "mlx5_0/1/1 ens0 10.0.0.7");
  EXPECT_EQ(Identity(nics.at(1)), "mlx5_0/1/3 ens0.9 10.0.9.7");
}

TEST(DetailsComeFromTheChosenPort) {
  FakeSystem system;
  AddTwoNics(system);
  Nic nic = system.Nics().at(1);
  nic = WithDetails(nic, system.root());
  EXPECT_EQ(nic.rate, "200 Gb/sec (4X HDR)");
  EXPECT_EQ(nic.ethernet_mtu.value(), 9000);
  EXPECT_EQ(nic.numa_node.value(), 1);
  EXPECT(!nic.traffic_class.has_value());
  EXPECT(!nic.has_unclear_traffic_class);
}

// What isn't a number, or can't be right, must not look like a detail.
TEST(DetailsThatMakeNoSenseAreUnknown) {
  for (const char* text : {"", "-1", "x", "1x", "0x1", "1.5", "99999999999"}) {
    FakeSystem system;
    AddTwoNics(system);
    Nic nic = system.Nics().at(0);
    system.Set("class/infiniband/mlx5_0/device/numa_node", text);
    system.Set("class/net/ens0/mtu", text);
    nic = WithDetails(nic, system.root());
    EXPECT(!nic.numa_node.has_value());
    EXPECT(!nic.ethernet_mtu.has_value());
  }
}

TEST(MissingDetailsAreUnknown) {
  FakeSystem system;
  AddTwoNics(system);
  Nic nic = system.Nics().at(0);
  system.Remove("class/infiniband/mlx5_0/device/numa_node");
  system.Remove("class/net/ens0/mtu");
  system.Remove("class/infiniband/mlx5_0/ports/1/rate");
  nic = WithDetails(nic, system.root());
  EXPECT(!nic.numa_node.has_value());
  EXPECT(!nic.ethernet_mtu.has_value());
  EXPECT_EQ(nic.rate, "");
}

TEST(TheFirstNumaNodeIsAsGoodAsAnyOther) {
  FakeSystem system;
  AddTwoNics(system);
  Nic nic = system.Nics().at(0);
  system.Set("class/infiniband/mlx5_0/device/numa_node", "0");
  nic = WithDetails(nic, system.root());
  EXPECT_EQ(nic.numa_node.value_or(-1), 0);
}

TEST(TrafficClassIsSetOrNotOrUnclear) {
  const struct {
    const char* line;
    std::optional<int> traffic_class;
    bool is_unclear;
  } cases[] = {{"", std::nullopt, false},
               {"something else", std::nullopt, false},
               {"Global tclass=0", 0, false},
               {"Global tclass=106", 106, false},
               {"Global tclass=255", 255, false},
               {"Global tclass=256", std::nullopt, true},
               {"Global tclass=-1", std::nullopt, true},
               {"Global tclass=", std::nullopt, true},
               {"Global tclass=0x6a", std::nullopt, true}};
  for (const auto& test_case : cases) {
    FakeSystem system;
    AddTwoNics(system);
    Nic nic = system.Nics().at(0);
    system.Set("class/infiniband/mlx5_0/tc/1/traffic_class", test_case.line);
    nic = WithDetails(nic, system.root());
    EXPECT(nic.traffic_class == test_case.traffic_class);
    EXPECT_EQ(nic.has_unclear_traffic_class, test_case.is_unclear);
  }
}

TEST(PortsHaveNumbers) {
  FakeSystem system;
  AddTwoNics(system);
  system.Set("class/infiniband/mlx5_0/ports/other/gids/0", "");
  system.Set("class/infiniband/mlx5_0/ports/0/gids/0", "");
  system.Set("class/infiniband/mlx5_0/ports/256/gids/0", "");
  EXPECT_EQ(system.Nics().size(), 2U);
}

TEST(OnlyIpv4AddressesInGidsCount) {
  FakeSystem system;
  for (const char* gid : {"", "x", "0000:0000:0000:0000:0000:ffff:0a00",
                          "10.0.0.7", "0000:0000:0000:0000:0000:fffe:0a00:0007",
                          "0001:0000:0000:0000:0000:ffff:0a00:0007",
                          "0000:0000:0000:0000:0000:ffff:0a00:00070"}) {
    system.Set("class/infiniband/mlx5_0/ports/1/gids/0", gid);
    system.Set("class/infiniband/mlx5_0/ports/1/gid_attrs/types/0", "RoCE v2");
    EXPECT_EQ(system.Nics().size(), 0U);
  }
  system.Set("class/infiniband/mlx5_0/ports/1/gids/0",
             "0000:0000:0000:0000:0000:ffff:0a00:0007");
  EXPECT_EQ(system.Nics().at(0).ipv4, "10.0.0.7");
}

// ---- What the user asks for ----

// Returns the identities of the NICs that `--nics=<names>` means.
std::string Chosen(const FakeSystem& system, const std::string& names) {
  std::string all;
  for (const Nic& nic : NicsNamed(names, system.Nics())) {
    all += (all.empty() ? "" : " | ") + Identity(nic);
  }
  return all;
}

TEST(NicsAreFoundByNameOrAddress) {
  FakeSystem system;
  AddTwoNics(system);
  EXPECT_EQ(Chosen(system, "mlx5_1"), "mlx5_1/1/4 ens1 10.0.1.7");
  EXPECT_EQ(Chosen(system, "10.0.1.7"), "mlx5_1/1/4 ens1 10.0.1.7");
  EXPECT_EQ(Chosen(system, " mlx5_1 , 10.0.0.7"),
            "mlx5_1/1/4 ens1 10.0.1.7 | mlx5_0/1/4 ens0 10.0.0.7");
}

TEST(UnknownNicsAreRefused) {
  FakeSystem system;
  AddTwoNics(system);
  for (const char* names : {"mlx5_2", "10.0.2.7", "mlx5_0,mlx5_2", "ens0"}) {
    EXPECT_ERROR(Chosen(system, names), "mlx5_0 (10.0.0.7)");
  }
  for (const char* names : {"mlx5_0,", ",mlx5_0", "mlx5_0,,mlx5_1", " "}) {
    EXPECT_ERROR(Chosen(system, names), "--nics");
  }
  EXPECT_ERROR(NicsNamed("mlx5_0", {}), "no RDMA NIC");
}

TEST(TheSameNicTwiceIsRefused) {
  FakeSystem system;
  AddTwoNics(system);
  EXPECT_ERROR(Chosen(system, "mlx5_0,mlx5_0"), "twice");
  EXPECT_ERROR(Chosen(system, "mlx5_0,mlx5_1,10.0.0.7"), "twice");
}

TEST(AmbiguousNamesAreRefused) {
  FakeSystem system;
  system.AddGid("mlx5_0", 1, 1, "10.0.0.7", "ens0");
  system.AddGid("mlx5_0", 2, 1, "10.0.2.7", "ens2");
  EXPECT_ERROR(Chosen(system, "mlx5_0"), "10.0.0.7");
  EXPECT_ERROR(Chosen(system, "mlx5_0"), "10.0.2.7");
  EXPECT_EQ(Chosen(system, "10.0.2.7"), "mlx5_0/2/1 ens2 10.0.2.7");
}

TEST(AddressOnTwoNicsIsRefused) {
  FakeSystem system;
  system.AddGid("mlx5_0", 1, 1, "10.0.0.7", "ens0");
  system.AddGid("mlx5_1", 1, 1, "10.0.0.7", "ens1");
  for (const char* name : {"10.0.0.7", "mlx5_0", "mlx5_1"}) {
    EXPECT_ERROR(Chosen(system, name), "mlx5_0 port 1");
    EXPECT_ERROR(Chosen(system, name), "mlx5_1 port 1");
  }
}

// ---- Which connection uses which NIC ----

std::vector<Path> Servers(size_t count) {
  std::vector<Path> servers;
  for (size_t i = 0; i < count; ++i) {
    Path path;
    path.ip = "192.0.2." + std::to_string(i + 1);
    servers.push_back(path);
  }
  return servers;
}

std::vector<Nic> NicsWithAddresses(size_t count) {
  std::vector<Nic> nics;
  for (size_t i = 0; i < count; ++i) {
    Nic nic;
    nic.ipv4 = "10.0.0." + std::to_string(i + 1);
    nics.push_back(nic);
  }
  return nics;
}

// Returns how much more often the most used name was used than the least used
// one. There are `names` of them, also if some are missing in `uses`.
size_t Difference(const std::map<std::string, size_t>& uses, size_t names) {
  size_t least = uses.size() < names ? 0 : SIZE_MAX;
  size_t most = 0;
  for (const auto& [name, count] : uses) {
    least = std::min(least, count);
    most = std::max(most, count);
  }
  return most - least;
}

TEST(EveryPairGetsConnectionsEvenly) {
  const struct {
    size_t servers;
    size_t nics;
  } cases[] = {{1, 1}, {1, 4}, {4, 1}, {2, 2}, {4, 2},
               {2, 4}, {3, 5}, {6, 4}, {16, 2}};
  for (const auto& [servers, nics] : cases) {
    const std::vector<Path> paths =
        PathsThrough(NicsWithAddresses(nics), Servers(servers));
    EXPECT_EQ(paths.size(), servers * nics);
    std::set<std::string> pairs;
    std::map<std::string, size_t> uses_of_server;
    std::map<std::string, size_t> uses_of_nic;
    bool is_even = true;
    for (const Path& path : paths) {
      EXPECT_EQ(path.source, "10.0.0." + std::to_string(path.nic + 1));
      pairs.insert(path.ip + " " + path.source);
      ++uses_of_server[path.ip];
      ++uses_of_nic[path.source];
      // Also after any number of them, because a job can have fewer
      // connections than there are pairs.
      is_even &= Difference(uses_of_server, servers) <= 1;
      is_even &= Difference(uses_of_nic, nics) <= 1;
    }
    EXPECT_EQ(pairs.size(), servers * nics);
    EXPECT(is_even);
  }
}

TEST(AutomaticChoiceFollowsTheRoutes) {
  FakeSystem system;
  AddTwoNics(system);
  std::map<std::string, std::string> local_addresses = {
      {"192.0.2.1", "10.0.1.7"},
      {"192.0.2.2", "10.0.0.7"},
      {"192.0.2.3", "10.0.1.7"}};
  const auto local_address = [&](const std::string& server) {
    return local_addresses.at(server);
  };
  const Routes routes = FollowRoutes(Servers(3), system.Nics(), local_address);
  EXPECT_EQ(routes.nics.size(), 2U);
  EXPECT_EQ(Identity(routes.nics.at(0)), "mlx5_1/1/4 ens1 10.0.1.7");
  EXPECT_EQ(Identity(routes.nics.at(1)), "mlx5_0/1/4 ens0 10.0.0.7");
  EXPECT_EQ(routes.paths.size(), 3U);
  for (const Path& path : routes.paths) {
    // Every connection is bound to what was found here. If the route changes
    // afterwards, it still leaves from the address of its NIC.
    EXPECT_EQ(path.source, local_addresses.at(path.ip));
    EXPECT_EQ(routes.nics.at(path.nic).ipv4, path.source);
  }
  local_addresses["192.0.2.3"] = "10.9.9.9";
  EXPECT_ERROR(FollowRoutes(Servers(3), system.Nics(), local_address),
               "10.9.9.9");
}

TEST(RouteThroughAnAmbiguousAddressIsRefused) {
  FakeSystem system;
  system.AddGid("mlx5_0", 1, 1, "10.0.0.7", "ens0");
  system.AddGid("mlx5_1", 1, 1, "10.0.0.7", "ens1");
  EXPECT_ERROR(
      FollowRoutes(Servers(1), system.Nics(),
                   [](const std::string& /*server*/) { return "10.0.0.7"; }),
      "mlx5_1 port 1");
}

// ---- What a connection really does. All of 127.0.0.0/8 is local. ----

// Returns a configuration for the store with one path per source address.
S3Config ConfigFrom(const FakeStore& store,
                    const std::vector<std::string>& sources) {
  S3Config config = store.Config(sources.size());
  for (size_t i = 0; i < sources.size(); ++i) {
    config.paths[i].source = sources[i];
  }
  return config;
}

TEST(ConnectionsLeaveFromTheAddressOfTheirPath) {
  FakeStore store;
  store.Put("key", "data");
  const S3Config config = ConfigFrom(store, {"127.0.0.2", "127.0.0.3", ""});
  for (const size_t index : {0U, 1U, 2U, 0U}) {
    S3Connection connection(&config, index);
    EXPECT(HeadObject(connection, "bucket", "key").has_value());
  }
  std::vector<std::string> clients;
  for (const StoreRequest& request : store.log()) {
    clients.push_back(request.client);
  }
  const std::vector<std::string> expected = {"127.0.0.2", "127.0.0.3",
                                             "127.0.0.1", "127.0.0.2"};
  EXPECT(clients == expected);
}

TEST(AddressThatIsGoneFailsAtOnce) {
  const FakeStore store;
  const S3Config config = ConfigFrom(store, {"192.0.2.77"});
  S3Connection connection(&config, 0);
  // The pause before a second attempt is 0.1 s. A busy machine can make one
  // failure as slow as that, but not all.
  double fastest = 1;
  for (int i = 0; i < 10 && fastest >= 0.1; ++i) {
    const double start = Now();
    EXPECT_ERROR(HeadObject(connection, "bucket", "key"), "192.0.2.77");
    fastest = std::min(fastest, Now() - start);
  }
  EXPECT_LT(fastest, 0.1);
  EXPECT(store.log().empty());
}

// Downloads one object by "RDMA", as often as asked.
class Downloads : public Source {
 public:
  explicit Downloads(int count) : left_(count) {}

  bool Next(Task& task, char* /*buffer*/) override {
    if (left_-- <= 0) {
      return false;
    }
    task.request.method = "GET";
    task.request.bucket = "bucket";
    task.request.key = "key";
    task.direction = Direction::kDownload;
    task.size = 100;
    return true;
  }

 private:
  std::atomic<int> left_;
};

// The slots of a thread share their connections. Those of another NIC
// must not be among them.
TEST(NicsCanShareAServer) {
  FakeNic nic;
  FakeStore store(&nic);
  store.Put("key", std::string(100, 'x'));
  const S3Config config = ConfigFrom(store, {"127.0.0.2", "127.0.0.3"});
  EngineConfig engine_config;
  engine_config.buffer_plan.threads = 1;
  engine_config.buffer_plan.concurrency = 8;
  Engine engine(&config, engine_config, &nic);
  Downloads source(200);
  engine.Run(source);
  std::map<std::string, int> requests;
  for (const StoreRequest& request : store.log()) {
    ++requests[request.client];
  }
  EXPECT_EQ(requests.size(), 2U);
  EXPECT(requests["127.0.0.2"] > 0);
  EXPECT(requests["127.0.0.3"] > 0);
}

TEST(RdmaIsNotTrustedIfTheConnectionUsesAnotherAddress) {
  FakeNic nic;
  FakeStore store(&nic);
  store.Put("key", std::string(100, 'x'));
  const S3Config config = ConfigFrom(store, {"127.0.0.2"});
  const EngineConfig engine_config;
  for (const bool other_address : {false, true}) {
    Engine engine(&config, engine_config, &nic);
    Downloads source(1);
    bind_does_nothing = other_address;
    if (other_address) {
      EXPECT_ERROR(engine.Run(source), "127.0.0.1 instead of 127.0.0.2");
    } else {
      engine.Run(source);
    }
    bind_does_nothing = false;
  }
  EXPECT_EQ(store.Count("GET"), 2U);  // No second attempt.
  EXPECT_EQ(nic.live_registrations(), 0U);
}

}  // namespace
}  // namespace verbs3
