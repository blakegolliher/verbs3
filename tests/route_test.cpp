// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Which NIC serves which connection, and that a connection really uses the
// address of its NIC. The system's NIC tables are files here.  W15.01
#include "route.h"

#include <dlfcn.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <sys/socket.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "engine.h"
#include "ops.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/testing.h"

namespace {

std::atomic<bool> bind_does_nothing{false};

}  // namespace

// Replaces the function of the C library, also for libcurl.
extern "C" int bind(int fd, const sockaddr* address, socklen_t size) noexcept {
  static const auto real =
      reinterpret_cast<int (*)(int, const sockaddr*, socklen_t)>(
          dlsym(RTLD_NEXT, "bind"));
  return bind_does_nothing ? 0 : real(fd, address, size);
}

namespace verbs3 {
namespace {

namespace fs = std::filesystem;

const std::string kZeroGid = "0000:0000:0000:0000:0000:0000:0000:0000";

// A directory with what the system says about its NICs
class FakeSystem {
 public:
  FakeSystem() {
    char name[] = "/tmp/verbs3-test-XXXXXX";
    EXPECT(mkdtemp(name) != nullptr);
    root_ = name;
  }
  ~FakeSystem() { fs::remove_all(root_); }

  // `gid` is an IPv4 address or a complete GID.
  void AddGid(const std::string& device, int port, int index,
              const std::string& gid, const std::string& netdev,
              const std::string& type = "RoCE v2") {
    const fs::path at =
        root_ / "class/infiniband" / device / "ports" / std::to_string(port);
    Write(at / "gids" / std::to_string(index), AsGid(gid));
    Write(at / "gid_attrs/types" / std::to_string(index), type);
    Write(at / "gid_attrs/ndevs" / std::to_string(index), netdev);
    Write(at / "rate", "200 Gb/sec (4X HDR)");
    Write(root_ / "class/infiniband" / device / "device/numa_node", "1");
    Write(root_ / "class/net" / netdev / "mtu", "9000");
  }
  std::vector<Nic> Nics() const { return roceNics(root_); }
  std::string root() const { return root_; }

 private:
  static std::string AsGid(const std::string& text) {
    unsigned b[4];
    if (sscanf(text.c_str(), "%u.%u.%u.%u", b, b + 1, b + 2, b + 3) != 4) {
      return text;
    }
    return strf("0000:0000:0000:0000:0000:ffff:%02x%02x:%02x%02x", b[0], b[1],
                b[2], b[3]);
  }
  static void Write(const fs::path& file, const std::string& line) {
    fs::create_directories(file.parent_path());
    std::ofstream(file) << line << "\n";
  }

  fs::path root_;
};

// Two NICs like those of a real host, with the entries that don't count
void AddTwoNics(FakeSystem& system) {
  for (const int n : {0, 1}) {
    const std::string device = "mlx5_" + std::to_string(n);
    const std::string netdev = "ens" + std::to_string(n);
    const std::string address = strf("10.0.%d.7", n);
    system.AddGid(device, 1, 0, "fe80:0000:0000:0000:0a20:e7ff:fed5:6564",
                  netdev);
    system.AddGid(device, 1, 2, address, netdev, "IB/RoCE v1");
    system.AddGid(device, 1, 3, kZeroGid, netdev);
    system.AddGid(device, 1, 4, address, netdev);
  }
}

std::string Identity(const Nic& nic) {
  return strf("%s/%d/%d %s %s", nic.ibdev.c_str(), nic.port, nic.gidIndex,
              nic.netdev.c_str(), nic.ipv4.c_str());
}

// ---- Which NICs there are ----

TEST(OnlyRoceV2AddressesCount) {
  FakeSystem system;
  AddTwoNics(system);
  const std::vector<Nic> nics = system.Nics();
  EXPECT_EQ(nics.size(), 2u);
  EXPECT_EQ(Identity(nics.at(0)), "mlx5_0/1/4 ens0 10.0.0.7");
  EXPECT_EQ(Identity(nics.at(1)), "mlx5_1/1/4 ens1 10.0.1.7");
  EXPECT(roceNics(system.root() + "/nothing-here").empty());
}

TEST(OnePortCanHaveSeveralAddresses) {
  FakeSystem system;
  system.AddGid("mlx5_0", 1, 1, "10.0.0.7", "ens0");
  system.AddGid("mlx5_0", 1, 3, "10.0.9.7", "ens0.9");  // a VLAN
  system.AddGid("mlx5_0", 1, 5, "10.0.0.7", "ens0");    // the same once more
  const std::vector<Nic> nics = system.Nics();
  EXPECT_EQ(nics.size(), 2u);
  EXPECT_EQ(Identity(nics.at(0)), "mlx5_0/1/1 ens0 10.0.0.7");
  EXPECT_EQ(Identity(nics.at(1)), "mlx5_0/1/3 ens0.9 10.0.9.7");
}

TEST(DetailsComeFromTheChosenPort) {
  FakeSystem system;
  AddTwoNics(system);
  Nic nic = system.Nics().at(1);
  readDetails(nic, system.root());
  EXPECT_EQ(nic.rate, "200 Gb/sec (4X HDR)");
  EXPECT_EQ(nic.netMtu, 9000);
  EXPECT_EQ(nic.numa, 1);
  EXPECT_EQ(nic.trafficClass, -1);
}

// ---- What the user asks for ----

std::string Chosen(const FakeSystem& system, const std::string& names) {
  std::string all;
  for (const Nic& nic : nicsNamed(names, system.Nics())) {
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
  EXPECT_ERROR(nicsNamed("mlx5_0", {}), "no RDMA NIC");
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
    servers.push_back({0, "192.0.2." + std::to_string(i + 1)});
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

size_t Difference(const std::map<std::string, size_t>& uses, size_t kinds) {
  size_t least = uses.size() < kinds ? 0 : SIZE_MAX;
  size_t most = 0;
  for (const auto& [name, count] : uses) {
    least = std::min(least, count);
    most = std::max(most, count);
  }
  return most - least;
}

TEST(EveryPairGetsConnectionsEvenly) {
  const std::pair<size_t, size_t> cases[] = {
      {1, 1}, {1, 4}, {4, 1}, {2, 2}, {4, 2}, {2, 4}, {3, 5}, {6, 4}, {16, 2}};
  for (const auto& [servers, nics] : cases) {
    const std::vector<Path> paths =
        pathsThrough(NicsWithAddresses(nics), Servers(servers));
    EXPECT_EQ(paths.size(), servers * nics);
    std::set<std::string> pairs;
    std::map<std::string, size_t> of_server;
    std::map<std::string, size_t> of_nic;
    bool even = true;
    for (const Path& path : paths) {
      EXPECT_EQ(path.source, "10.0.0." + std::to_string(path.nic + 1));
      pairs.insert(path.ip + " " + path.source);
      ++of_server[path.ip];
      ++of_nic[path.source];
      // Also after any number of them, because a job can have fewer
      // connections than there are pairs.
      even &= Difference(of_server, servers) <= 1;
      even &= Difference(of_nic, nics) <= 1;
    }
    EXPECT_EQ(pairs.size(), servers * nics);
    EXPECT(even);
  }
}

TEST(AutomaticChoiceFollowsTheRoutes) {
  FakeSystem system;
  AddTwoNics(system);
  std::map<std::string, std::string> route = {{"192.0.2.1", "10.0.1.7"},
                                              {"192.0.2.2", "10.0.0.7"},
                                              {"192.0.2.3", "10.0.1.7"}};
  const auto local = [&](const std::string& server) {
    return route.at(server);
  };
  std::vector<Path> servers = Servers(3);
  const std::vector<Nic> nics = followRoutes(servers, system.Nics(), local);
  EXPECT_EQ(nics.size(), 2u);
  EXPECT_EQ(Identity(nics.at(0)), "mlx5_1/1/4 ens1 10.0.1.7");
  EXPECT_EQ(Identity(nics.at(1)), "mlx5_0/1/4 ens0 10.0.0.7");
  for (const Path& path : servers) {
    // Every connection is bound to what was found here. If the route changes
    // afterwards, it still leaves from the address of its NIC.
    EXPECT_EQ(path.source, route.at(path.ip));
    EXPECT_EQ(nics.at(path.nic).ipv4, path.source);
  }
  route["192.0.2.3"] = "10.9.9.9";
  std::vector<Path> unchanged = Servers(3);
  EXPECT_ERROR(followRoutes(unchanged, system.Nics(), local), "10.9.9.9");
  EXPECT_EQ(unchanged.at(0).source, "");
}

TEST(RouteThroughAnAmbiguousAddressIsRefused) {
  FakeSystem system;
  system.AddGid("mlx5_0", 1, 1, "10.0.0.7", "ens0");
  system.AddGid("mlx5_1", 1, 1, "10.0.0.7", "ens1");
  std::vector<Path> servers = Servers(1);
  EXPECT_ERROR(followRoutes(servers, system.Nics(),
                            [](const std::string&) { return "10.0.0.7"; }),
               "mlx5_1 port 1");
}

// ---- What a connection really does. All of 127.0.0.0/8 is local. ----

// The config of a store with one path per source address
S3Config From(const FakeStore& store, const std::vector<std::string>& sources) {
  S3Config config = store.Config(sources.size());
  for (size_t i = 0; i < sources.size(); ++i) {
    config.paths[i].source = sources[i];
  }
  return config;
}

TEST(ConnectionsLeaveFromTheAddressOfTheirPath) {
  FakeStore store;
  store.Put("key", "data");
  const S3Config config = From(store, {"127.0.0.2", "127.0.0.3", ""});
  for (const size_t i : {0, 1, 2, 0}) {
    S3Conn connection(config, i);
    EXPECT(headObject(connection, "bucket", "key").has_value());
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
  FakeStore store;
  const S3Config config = From(store, {"192.0.2.77"});
  S3Conn connection(config, 0);
  const double start = now();
  EXPECT_ERROR(headObject(connection, "bucket", "key"), "192.0.2.77");
  EXPECT(now() - start < 0.09);  // the pause before a second attempt is 0.1 s
  EXPECT(store.log().empty());
}

// Downloads one object by "RDMA".
class OneDownload : public Source {
 public:
  bool next(size_t, Task& task, char*) override {
    if (done_.exchange(true)) {
      return false;
    }
    task.req.method = "GET";
    task.req.bucket = "bucket";
    task.req.key = "key";
    task.transfer = Transfer::kDownload;
    task.len = 100;
    return true;
  }

 private:
  std::atomic<bool> done_{false};
};

TEST(RdmaIsNotTrustedIfTheConnectionUsesAnotherAddress) {
  FakeNic nic;
  FakeStore store(&nic);
  store.Put("key", std::string(100, 'x'));
  const S3Config config = From(store, {"127.0.0.2"});
  EngineConfig engine_config;
  for (const bool other_address : {false, true}) {
    Engine engine(config, engine_config, &nic);
    OneDownload source;
    bind_does_nothing = other_address;
    if (other_address) {
      EXPECT_ERROR(engine.run(source), "127.0.0.1 instead of 127.0.0.2");
    } else {
      engine.run(source);
    }
    bind_does_nothing = false;
  }
  EXPECT_EQ(store.Count("GET"), 2u);  // no second attempt
  EXPECT_EQ(nic.live_registrations(), 0u);
}

}  // namespace
}  // namespace verbs3
