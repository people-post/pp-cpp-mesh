#include "mesh/reachability/PcpWire.h"
#include "mesh/reachability/RouterPortMapper.h"

#include <gtest/gtest.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace pcp = pp::mesh::pcp;
using pp::mesh::RouterMappingProtocol;

namespace {

/** A router's PCP / NAT-PMP port on loopback: answers as `kind` says, and keeps every request. */
class FakeRouter {
public:
  enum class Kind { Pcp, NatPmp, PcpRefuses, Silent };

  FakeRouter(Kind kind, bool ipv6 = false) : kind_(kind) {
#if defined(_WIN32)
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
#endif
    fd_ = socket(ipv6 ? AF_INET6 : AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_storage addr{};
    socklen_t len = 0;
    if (ipv6) {
      auto* v6 = reinterpret_cast<sockaddr_in6*>(&addr);
      v6->sin6_family = AF_INET6;
      v6->sin6_addr = in6addr_loopback;
      len = sizeof(sockaddr_in6);
    } else {
      auto* v4 = reinterpret_cast<sockaddr_in*>(&addr);
      v4->sin_family = AF_INET;
      v4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      len = sizeof(sockaddr_in);
    }
    ok_ = bind(fd_, reinterpret_cast<sockaddr*>(&addr), len) == 0 &&
          getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0;
    port_ = ntohs(ipv6 ? reinterpret_cast<sockaddr_in6*>(&addr)->sin6_port
                       : reinterpret_cast<sockaddr_in*>(&addr)->sin_port);
#if defined(_WIN32)
    DWORD timeout = 50;
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
    timeval timeout{0, 50000};
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif
    thread_ = std::thread([this] { Serve(); });
  }

  ~FakeRouter() {
    stop_ = true;
    thread_.join();
#if defined(_WIN32)
    closesocket(fd_);
    WSACleanup();
#else
    close(fd_);
#endif
  }

  bool ok() const { return ok_; }
  uint16_t port() const { return port_; }
  /** PCP deletes (lifetime 0) go unanswered from now on: a router that lost the mapping, or one that is busy. */
  void IgnoreDeletes() { ignore_deletes_ = true; }
  std::vector<std::vector<uint8_t>> Requests() {
    std::lock_guard lock(mu_);
    return requests_;
  }
  /**
   * The requests with resends left out. The mapper sends a request again, byte for byte, when no answer came within
   * 250 ms, so a loaded host makes resends of answered requests; a request the same as the one before it is one.
   */
  std::vector<std::vector<uint8_t>> Asked() {
    std::vector<std::vector<uint8_t>> asked;
    for (std::vector<uint8_t>& request : Requests()) {
      if (asked.empty() || asked.back() != request) {
        asked.push_back(std::move(request));
      }
    }
    return asked;
  }

private:
  void Serve() {
    std::vector<uint8_t> buf(1100);
    while (!stop_) {
      sockaddr_storage from{};
      socklen_t from_len = sizeof(from);
      const auto got = recvfrom(fd_, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
                                reinterpret_cast<sockaddr*>(&from), &from_len);
      if (got <= 0) {
        continue;
      }
      std::vector<uint8_t> request(buf.begin(), buf.begin() + got);
      {
        std::lock_guard lock(mu_);
        requests_.push_back(request);
      }
      const auto answer = Answer(request);
      if (!answer.empty()) {
        sendto(fd_, reinterpret_cast<const char*>(answer.data()), static_cast<int>(answer.size()), 0,
               reinterpret_cast<sockaddr*>(&from), from_len);
      }
    }
  }

  std::vector<uint8_t> Answer(const std::vector<uint8_t>& request) {
    if (kind_ == Kind::Silent || request.size() < 2) {
      return {};
    }
    if (ignore_deletes_ && request[0] == pcp::kVersion && request.size() >= 8 &&
        (request[4] | request[5] | request[6] | request[7]) == 0) {
      return {};
    }
    if (request[0] == pcp::kVersion) {
      if (kind_ == Kind::NatPmp) {
        return {0, static_cast<uint8_t>(0x80 | request[1]), 0, 1, 0, 0, 0, 1};
      }
      std::vector<uint8_t> answer(request.begin(), request.begin() + pcp::kMapSize);
      answer[1] = 0x81;
      answer[2] = 0;
      answer[3] = kind_ == Kind::PcpRefuses ? 2 : 0;
      for (size_t i = 8; i < 24; ++i) {
        answer[i] = 0; // epoch, reserved
      }
      answer[11] = 1;
      if (kind_ == Kind::Pcp && pcp::IsIpv4Mapped(*pcp::AddressFromString(pcp::AddressToString(
                                    *reinterpret_cast<const pcp::Address*>(request.data() + 8))))) {
        const auto external = *pcp::AddressFromString("11.0.0.2");
        std::memcpy(answer.data() + 44, external.data(), 16);
        answer[42] = 0xc3;
        answer[43] = 0x50; // 50000
      }
      return answer;
    }
    if (kind_ != Kind::NatPmp || request[0] != 0) {
      return {};
    }
    if (request[1] == 0) {
      return {0, 128, 0, 0, 0, 0, 0, 1, 100, 64, 0, 9};
    }
    // Map UDP: echo the internal port, give the suggested one (or 40001), the asked lifetime.
    std::vector<uint8_t> answer = {0,          129,        0,           0,          0,          0,
                                   0,          1,          request[4],  request[5], request[6], request[7],
                                   request[8], request[9], request[10], request[11]};
    if (request[6] == 0 && request[7] == 0 && (request[8] | request[9] | request[10] | request[11]) != 0) {
      answer[10] = 0x9c;
      answer[11] = 0x41;
    }
    return answer;
  }

  Kind kind_;
#if defined(_WIN32)
  SOCKET fd_;
#else
  int fd_;
#endif
  bool ok_ = false;
  uint16_t port_ = 0;
  std::atomic<bool> stop_{false};
  std::atomic<bool> ignore_deletes_{false};
  std::mutex mu_;
  std::vector<std::vector<uint8_t>> requests_;
  std::thread thread_;
};

pp::mesh::RouterMapperDeps Deps(const FakeRouter& router, bool ipv6 = false) {
  pp::mesh::RouterMapperDeps deps;
  deps.discover = [ipv6] {
    pp::mesh::router_net::Gateways gateways;
    gateways.ipv4 = "127.0.0.1";
    if (ipv6) {
      gateways.ipv6 = "::1";
    }
    return gateways;
  };
  deps.server_port = router.port();
  deps.upnp = false;
  return deps;
}

pp::mesh::RouterMapRequest Request() {
  pp::mesh::RouterMapRequest request;
  request.internal_port = 4001;
  request.lifetime_s = 7200;
  request.wait = std::chrono::milliseconds(600);
  return request;
}

uint32_t Lifetime(const std::vector<uint8_t>& pcp_request) {
  return (static_cast<uint32_t>(pcp_request[4]) << 24) | (static_cast<uint32_t>(pcp_request[5]) << 16) |
         (static_cast<uint32_t>(pcp_request[6]) << 8) | pcp_request[7];
}

} // namespace

TEST(RouterPortMapperTest, PcpMapsRenewsWithTheSameNonceAndReleases) {
  FakeRouter router(FakeRouter::Kind::Pcp);
  ASSERT_TRUE(router.ok());
  pp::mesh::RouterPortMapper mapper(Deps(router));
  auto signals = mapper.Map(Request());
  EXPECT_TRUE(signals.tried);
  EXPECT_EQ(signals.protocol, RouterMappingProtocol::Pcp);
  EXPECT_EQ(signals.external_ip, "11.0.0.2");
  EXPECT_EQ(signals.external_port, 50000);
  EXPECT_EQ(signals.lifetime_s, 7200u);
  EXPECT_TRUE(mapper.Holds());

  signals = mapper.Map(Request()); // the climb's renewal
  EXPECT_EQ(signals.protocol, RouterMappingProtocol::Pcp);
  mapper.Release();
  EXPECT_FALSE(mapper.Holds());

  const auto requests = router.Asked();
  ASSERT_EQ(requests.size(), 3u);
  EXPECT_TRUE(std::equal(requests[0].begin() + 24, requests[0].begin() + 36, requests[1].begin() + 24));
  EXPECT_EQ(requests[1][42], 0xc3); // asks for the port it holds
  EXPECT_EQ(Lifetime(requests[1]), 7200u);
  EXPECT_EQ(Lifetime(requests[2]), 0u); // delete
  EXPECT_TRUE(std::equal(requests[0].begin() + 24, requests[0].begin() + 36, requests[2].begin() + 24));
}

// The socket reopened on another port: the mapping held for the old one is deleted before the new port is mapped.
TEST(RouterPortMapperTest, AnotherInternalPortDeletesTheOldMappingFirst) {
  FakeRouter router(FakeRouter::Kind::Pcp);
  ASSERT_TRUE(router.ok());
  pp::mesh::RouterPortMapper mapper(Deps(router));
  ASSERT_EQ(mapper.Map(Request()).protocol, RouterMappingProtocol::Pcp);

  pp::mesh::RouterMapRequest moved = Request();
  moved.internal_port = 4002;
  EXPECT_EQ(mapper.Map(moved).protocol, RouterMappingProtocol::Pcp);
  EXPECT_TRUE(mapper.Holds());

  const auto requests = router.Asked();
  ASSERT_EQ(requests.size(), 3u);
  // The delete: the old mapping's nonce and internal port, lifetime 0.
  EXPECT_EQ(Lifetime(requests[1]), 0u);
  EXPECT_TRUE(std::equal(requests[0].begin() + 24, requests[0].begin() + 36, requests[1].begin() + 24));
  EXPECT_EQ((requests[1][40] << 8) | requests[1][41], 4001);
  // Then a fresh mapping for the new port.
  EXPECT_EQ(Lifetime(requests[2]), 7200u);
  EXPECT_FALSE(std::equal(requests[0].begin() + 24, requests[0].begin() + 36, requests[2].begin() + 24));
  EXPECT_EQ((requests[2][40] << 8) | requests[2][41], 4002);
}

// The delete of the old port's mapping goes unanswered: the new port is still mapped, after at most the delete's own
// short wait.
TEST(RouterPortMapperTest, AnUnansweredDeleteOfTheOldPortStillMapsTheNewOne) {
  FakeRouter router(FakeRouter::Kind::Pcp);
  ASSERT_TRUE(router.ok());
  pp::mesh::RouterPortMapper mapper(Deps(router));
  ASSERT_EQ(mapper.Map(Request()).protocol, RouterMappingProtocol::Pcp);
  router.IgnoreDeletes();

  pp::mesh::RouterMapRequest moved = Request();
  moved.internal_port = 4002;
  const auto started = std::chrono::steady_clock::now();
  const auto signals = mapper.Map(moved);
  const auto took = std::chrono::steady_clock::now() - started;
  EXPECT_EQ(signals.protocol, RouterMappingProtocol::Pcp) << signals.error;
  EXPECT_TRUE(mapper.Holds());
  EXPECT_LT(took, std::chrono::milliseconds(2000)) << "the unanswered delete waits its own 0.5 s only";

  const auto requests = router.Asked();
  ASSERT_EQ(requests.size(), 3u);
  EXPECT_EQ(Lifetime(requests[1]), 0u);
  EXPECT_EQ((requests[2][40] << 8) | requests[2][41], 4002);
  EXPECT_EQ(Lifetime(requests[2]), 7200u);
}

TEST(RouterPortMapperTest, ItAsksForAnotherPortThanTheSeedFlows) {
  FakeRouter router(FakeRouter::Kind::NatPmp);
  ASSERT_TRUE(router.ok());
  pp::mesh::RouterPortMapper mapper(Deps(router));
  auto request = Request();
  request.avoid_external_port = 4001; // the NAT already gives the seed's conversation 4001
  const auto signals = mapper.Map(request);
  EXPECT_EQ(signals.protocol, RouterMappingProtocol::NatPmp);
  EXPECT_EQ(signals.external_port, 4002);
  const auto requests = router.Requests();
  ASSERT_GE(requests.size(), 3u);
  EXPECT_EQ(requests[0][42], 0x0f); // PCP's suggestion: 4002
  EXPECT_EQ(requests[0][43], 0xa2);
}

TEST(RouterPortMapperTest, NatPmpRouterAnswersPcpAndMapsInNatPmp) {
  FakeRouter router(FakeRouter::Kind::NatPmp);
  ASSERT_TRUE(router.ok());
  pp::mesh::RouterPortMapper mapper(Deps(router));
  auto signals = mapper.Map(Request());
  EXPECT_EQ(signals.protocol, RouterMappingProtocol::NatPmp);
  EXPECT_EQ(signals.external_ip, "100.64.0.9"); // a carrier NAT's: the verdict says so
  EXPECT_EQ(signals.external_port, 4001);
  EXPECT_EQ(signals.lifetime_s, 7200u);

  signals = mapper.Map(Request()); // renewal goes straight to NAT-PMP
  EXPECT_EQ(signals.protocol, RouterMappingProtocol::NatPmp);
  mapper.Release();
  const auto requests = router.Asked();
  ASSERT_EQ(requests.size(), 6u); // PCP, address, map; address, map; delete
  EXPECT_EQ(requests[0][0], pcp::kVersion);
  EXPECT_EQ(requests[3][0], 0);
  EXPECT_EQ(requests[5], pcp::natpmp::EncodeMapUdp(4001, 0, 0));
}

TEST(RouterPortMapperTest, RefusalAndSilenceAreTold) {
  {
    FakeRouter router(FakeRouter::Kind::PcpRefuses);
    ASSERT_TRUE(router.ok());
    pp::mesh::RouterPortMapper mapper(Deps(router));
    const auto signals = mapper.Map(Request());
    EXPECT_EQ(signals.protocol, RouterMappingProtocol::None);
    EXPECT_TRUE(signals.refused);
    EXPECT_FALSE(mapper.Holds());
  }
  {
    FakeRouter router(FakeRouter::Kind::Silent);
    ASSERT_TRUE(router.ok());
    pp::mesh::RouterPortMapper mapper(Deps(router));
    const auto began = std::chrono::steady_clock::now();
    const auto signals = mapper.Map(Request());
    EXPECT_EQ(signals.protocol, RouterMappingProtocol::None);
    EXPECT_FALSE(signals.refused);
    EXPECT_FALSE(signals.error.empty());
    EXPECT_LT(std::chrono::steady_clock::now() - began, std::chrono::seconds(3));
    EXPECT_GE(router.Requests().size(), 2u); // resent while it waited
  }
}

TEST(RouterPortMapperTest, NoGatewayIsNoMapping) {
  pp::mesh::RouterMapperDeps deps;
  deps.discover = [] { return pp::mesh::router_net::Gateways{}; };
  deps.upnp = false;
  pp::mesh::RouterPortMapper mapper(deps);
  const auto signals = mapper.Map(Request());
  EXPECT_TRUE(signals.tried);
  EXPECT_EQ(signals.protocol, RouterMappingProtocol::None);
  EXPECT_FALSE(signals.refused);
}

TEST(RouterPortMapperTest, PcpOpensAnIpv6Pinhole) {
  FakeRouter router(FakeRouter::Kind::Pcp, /*ipv6=*/true);
  if (!router.ok()) {
    GTEST_SKIP() << "no IPv6 loopback";
  }
  auto deps = Deps(router, /*ipv6=*/true);
  deps.discover = [] {
    pp::mesh::router_net::Gateways gateways;
    gateways.ipv6 = "::1";
    return gateways;
  };
  pp::mesh::RouterPortMapper mapper(deps);
  auto request = Request();
  request.global_ipv6 = "::1"; // the request comes from the address it opens
  const auto signals = mapper.Map(request);
  EXPECT_EQ(signals.pinhole_ip, "::1");
  EXPECT_EQ(signals.pinhole_port, 4001);
  EXPECT_EQ(signals.protocol, RouterMappingProtocol::Pcp);
  mapper.Release();
  const auto requests = router.Asked();
  ASSERT_EQ(requests.size(), 2u);
  EXPECT_EQ(Lifetime(requests[1]), 0u);
}

// The socket reopened on another port: the IPv6 pinhole held for the old one is deleted before the new port's opens.
TEST(RouterPortMapperTest, AnotherInternalPortDeletesTheOldPinholeFirst) {
  FakeRouter router(FakeRouter::Kind::Pcp, /*ipv6=*/true);
  if (!router.ok()) {
    GTEST_SKIP() << "no IPv6 loopback";
  }
  auto deps = Deps(router, /*ipv6=*/true);
  deps.discover = [] {
    pp::mesh::router_net::Gateways gateways;
    gateways.ipv6 = "::1";
    return gateways;
  };
  pp::mesh::RouterPortMapper mapper(deps);
  auto request = Request();
  request.global_ipv6 = "::1";
  ASSERT_EQ(mapper.Map(request).pinhole_port, 4001);

  request.internal_port = 4002;
  const auto signals = mapper.Map(request);
  EXPECT_EQ(signals.pinhole_port, 4002);
  EXPECT_TRUE(mapper.Holds());

  const auto requests = router.Asked();
  ASSERT_EQ(requests.size(), 3u);
  // The delete: the old pinhole's nonce and internal port, lifetime 0.
  EXPECT_EQ(Lifetime(requests[1]), 0u);
  EXPECT_TRUE(std::equal(requests[0].begin() + 24, requests[0].begin() + 36, requests[1].begin() + 24));
  EXPECT_EQ((requests[1][40] << 8) | requests[1][41], 4001);
  // Then a fresh pinhole for the new port.
  EXPECT_EQ(Lifetime(requests[2]), 7200u);
  EXPECT_FALSE(std::equal(requests[0].begin() + 24, requests[0].begin() + 36, requests[2].begin() + 24));
  EXPECT_EQ((requests[2][40] << 8) | requests[2][41], 4002);
}

TEST(RouterNetTest, DiscoversWithoutFailing) {
  // Whatever this machine has (a CI runner may have no IPv6 route): it must read the table, not crash.
  const auto gateways = pp::mesh::router_net::DiscoverGateways();
  std::printf("gateways: ipv4=%s ipv6=%s scope=%u\n", gateways.ipv4.c_str(), gateways.ipv6.c_str(),
              static_cast<unsigned>(gateways.ipv6_scope));
  if (!gateways.ipv4.empty()) {
    EXPECT_TRUE(pcp::AddressFromString(gateways.ipv4));
  }
}
