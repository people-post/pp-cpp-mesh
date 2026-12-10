// The mesh's local network switch (MeshHost::SetLocalNetworkAllowed): on iOS and macOS the first send to the local network
// raises the system's "Local Network" alert, so an app that asks in context keeps the mesh off it until then.
#include "mesh/host/LocalNetworkGate.h"

#include "amp/L1/DatagramIo.h"
#include "amp/link/AmpStack.h"
#include "common/metrics/MetricsRegistry.h"
#include "crypto/MlDsa.h"
#include "crypto/PeerId.h"
#include "mesh/host/MeshHost.h"
#include "mesh/host/MeshHostInternal.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace pp::mesh {
namespace {

using pp::adp::IpEndpoint;

IpEndpoint V6(std::initializer_list<uint8_t> head, std::initializer_list<uint8_t> tail = {}) {
  std::array<uint8_t, 16> bytes{};
  size_t i = 0;
  for (uint8_t b : head) {
    bytes[i++] = b;
  }
  i = 16 - tail.size();
  for (uint8_t b : tail) {
    bytes[i++] = b;
  }
  return IpEndpoint::V6(bytes, 4000);
}

IpEndpoint Mapped(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
  return V6({}, {0xFF, 0xFF, a, b, c, d});
}

TEST(LocalNetworkGateTest, TheLocalNetworkIsWhatRaisesTheSystemsAlert) {
  for (const IpEndpoint& local :
       {IpEndpoint::V4(10, 1, 2, 3, 1), IpEndpoint::V4(172, 16, 0, 1, 1), IpEndpoint::V4(172, 31, 255, 255, 1),
        IpEndpoint::V4(192, 168, 1, 77, 1), IpEndpoint::V4(169, 254, 3, 4, 1), IpEndpoint::V4(224, 0, 0, 251, 5353),
        IpEndpoint::V4(239, 255, 255, 250, 1900), IpEndpoint::V4(255, 255, 255, 255, 1), V6({0xFE, 0x80}, {1}),
        V6({0xFD, 0x12}, {1}), V6({0xFC, 0x00}, {1}), V6({0xFF, 0x02}, {0xFB}), Mapped(192, 168, 1, 5),
        Mapped(10, 0, 0, 1), Mapped(224, 0, 0, 251)}) {
    EXPECT_TRUE(IsLocalNetworkDestination(local)) << "family " << static_cast<int>(local.family);
  }
  for (const IpEndpoint& other :
       {IpEndpoint::V4(8, 8, 8, 8, 1), IpEndpoint::V4(172, 15, 255, 255, 1), IpEndpoint::V4(172, 32, 0, 0, 1),
        IpEndpoint::V4(203, 0, 113, 7, 1), IpEndpoint::V4(100, 64, 0, 1, 1), IpEndpoint::V4(127, 0, 0, 1, 1),
        V6({0x20, 0x01, 0x0D, 0xB8}, {1}), V6({}, {1}), Mapped(8, 8, 8, 8), Mapped(127, 0, 0, 1)}) {
    EXPECT_FALSE(IsLocalNetworkDestination(other)) << "family " << static_cast<int>(other.family);
  }
}

/** Counts what reaches the socket. */
class CountingIo final : public pp::adp::DatagramIo {
public:
  Roe<void> SendTo(const IpEndpoint& peer, std::span<const uint8_t>) override {
    sent.push_back(peer);
    return {};
  }
  Roe<void> SendWithTtl(const IpEndpoint& peer, std::span<const uint8_t> datagram, int) override {
    return SendTo(peer, datagram);
  }
  Roe<std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>> RecvFrom() override {
    ++reads;
    return std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>{};
  }
  IpEndpoint LocalEndpoint() const override { return IpEndpoint::V4(0, 0, 0, 0, 4000); }
  std::vector<IpEndpoint> sent;
  int reads = 0;
};

TEST(LocalNetworkGateTest, OffItRefusesTheLocalNetworkAsUnreachableAndPassesTheRest) {
  auto inner = std::make_shared<CountingIo>();
  LocalNetworkGateIo gate(inner);
  std::vector<std::pair<IpEndpoint, bool>> reported;
  gate.SetOnRefused([&](const IpEndpoint& peer, bool first) { reported.emplace_back(peer, first); });
  const std::array<uint8_t, 3> bytes{1, 2, 3};
  const IpEndpoint lan = IpEndpoint::V4(192, 168, 1, 77, 4000);
  const IpEndpoint wan = IpEndpoint::V4(203, 0, 113, 7, 4000);

  EXPECT_TRUE(gate.Allowed()) << "on by default: nothing changes until the app says";
  EXPECT_TRUE(gate.SendTo(lan, bytes));
  ASSERT_EQ(inner->sent.size(), 1u);

  gate.SetAllowed(false);
  const Roe<void> refused = gate.SendTo(lan, bytes);
  ASSERT_FALSE(refused);
  EXPECT_TRUE(pp::adp::IsUnreachableSendError(refused.error())) << "the link drops the association at once";
  EXPECT_FALSE(gate.SendWithTtl(lan, bytes, 2)) << "a NAT primer too";
  const std::array<std::span<const uint8_t>, 2> parts{std::span<const uint8_t>(bytes), std::span<const uint8_t>(bytes)};
  EXPECT_FALSE(gate.SendSegments(Mapped(192, 168, 1, 77), parts, bytes.size())) << "and through a dual-stack socket";
  EXPECT_TRUE(gate.SendTo(wan, bytes)) << "the internet still goes";
  ASSERT_EQ(inner->sent.size(), 2u);
  EXPECT_EQ(inner->sent.back(), wan);
  EXPECT_EQ(gate.Refused(), 3u);
  ASSERT_EQ(reported.size(), 3u);
  EXPECT_TRUE(reported[0].second) << "the first refusal of a destination is reported as such";
  EXPECT_FALSE(reported[1].second);
  EXPECT_TRUE(reported[2].second) << "the mapped form is another destination";

  (void)gate.RecvFrom();
  EXPECT_EQ(inner->reads, 1) << "receiving passes through";

  gate.SetAllowed(true);
  EXPECT_TRUE(gate.SendTo(lan, bytes));
  gate.SetAllowed(false);
  EXPECT_FALSE(gate.SendTo(lan, bytes));
  EXPECT_TRUE(reported.back().second) << "after a switch-off each destination is reported again";
}

// A started host: off before Start, a dial to a LAN address fails at once and nothing leaves for it.
TEST(LocalNetworkGateTest, AHostThatMayNotUseTheLocalNetworkFailsALanDialAtOnce) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(keys);
  auto other = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(other);
  auto other_id = crypto::PeerIdFromMlDsaPublicKey(other->public_key);
  ASSERT_TRUE(other_id);

  MetricsRegistry metrics;
  MeshHost host{MeshExecutors{}, metrics};
  host.SetLocalNetworkAllowed(false);
  EXPECT_FALSE(host.LocalNetworkAllowed());
  MeshHostConfig config;
  config.mesh_enabled = true;
  config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
  config.host.device_ml_dsa_public_key = std::move(keys->public_key);
  ASSERT_TRUE(host.Start(config).isOk());

  ASSERT_TRUE(host.RegisterEndpoint("lan", "/ip4/192.168.1.77/udp/40000/adp/2/p2p/" + *other_id).isOk());
  auto done = std::make_shared<std::atomic<int>>(0); // 1: failed, 2: connected
  const auto start = std::chrono::steady_clock::now();
  MeshHostInternal::Amp(host)->Runtime().EnsureAssociation("lan",
                                                           [done](pp::amp::LinkRoe r) { done->store(r ? 2 : 1); });
  for (int i = 0; i < 300 && done->load() == 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_EQ(done->load(), 1) << "the dial failed";
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(3)) << "at once, as unreachable";
  EXPECT_GE(metrics.Counter("pp_local_network_sends_refused", "").Value(), 1u);

  host.SetLocalNetworkAllowed(true);
  EXPECT_TRUE(host.LocalNetworkAllowed());
  host.Stop();
}

} // namespace
} // namespace pp::mesh
