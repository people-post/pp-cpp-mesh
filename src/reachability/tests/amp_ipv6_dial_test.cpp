#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L1/Types.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "crypto/MlDsa.h"
#include "mesh/reachability/Reachability.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <array>
#include <memory>
#include <string>

namespace pp::mesh {
namespace {

TEST(AmpIpv6DialTest, PreferGlobalIpv6WhenRegisteringMixedAddrs) {
  // Mirrors MeshConnectivity::RegisterPeerListenMultiaddrs: RegisterEndpoints(best-first).
  ASSERT_GE(sodium_init(), 0);
  auto clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  auto hub = pp::adp::MemoryDatagramIo::MakeHub();
  std::array<uint8_t, 16> bytes{};
  bytes[0] = 0x20;
  bytes[1] = 0x01;
  bytes[2] = 0x0d;
  bytes[3] = 0xb8;
  bytes[15] = 0x55;
  const auto addr = pp::adp::IpEndpoint::V6(bytes, 19001);
  auto io = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr);
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(static_cast<bool>(keys));
  pp::amp::AmpStack::Config local;
  local.identity.ml_dsa_secret_key = std::move(keys->secret_key);
  local.identity.ml_dsa_public_key = std::move(keys->public_key);
  local.local_peer_id = "QmLocal";
  auto stack = pp::amp::AmpStack::Create(io, clock, std::move(local));
  ASSERT_TRUE(static_cast<bool>(stack));
  pp::amp::AmpRuntime& runtime = (*stack)->Runtime();

  const std::string lan = "/ip4/192.168.1.50/udp/19001/adp/2/p2p/QmRemote";
  auto v6 = pp::amp::FormatAdpMultiaddr(addr, "QmRemote");
  ASSERT_TRUE(static_cast<bool>(v6));
  const auto ranked = RankAmpDialMultiaddrs({lan, *v6});
  ASSERT_GE(ranked.size(), 2u);
  EXPECT_EQ(ranked.front().find("/ip6/"), 0u);

  // The dial book's candidate list behind it (two, the LAN one next) is Amp's (its DialBook tests); the mesh reads
  // what a host can: the preferred address is the global IPv6 one.
  ASSERT_TRUE(static_cast<bool>(runtime.RegisterEndpoints("remote", ranked)));
  auto preferred = runtime.PreferredMultiaddr("remote");
  ASSERT_TRUE(preferred.has_value());
  EXPECT_EQ(preferred->find("/ip6/"), 0u) << *preferred;
  EXPECT_TRUE(runtime.GetLinkSnapshot("remote").has_endpoint);
  EXPECT_EQ(runtime.GetLinkSnapshot("remote").multiaddr.find("/ip6/"), 0u);
}

TEST(AmpIpv6DialTest, EnsureAssociationOverMemoryIoIpv6) {
  ASSERT_GE(sodium_init(), 0);
  auto clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  auto hub = pp::adp::MemoryDatagramIo::MakeHub();
  std::array<uint8_t, 16> a{};
  a[0] = 0x20;
  a[1] = 0x01;
  a[2] = 0x0d;
  a[3] = 0xb8;
  a[15] = 0x01;
  std::array<uint8_t, 16> b = a;
  b[15] = 0x02;
  const auto addr_a = pp::adp::IpEndpoint::V6(a, 1000);
  const auto addr_b = pp::adp::IpEndpoint::V6(b, 2000);
  auto io_a = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_a);
  auto io_b = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_b);

  auto alice_keys = crypto::MlDsa::GenerateKeyPair();
  auto bob_keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(static_cast<bool>(alice_keys));
  ASSERT_TRUE(static_cast<bool>(bob_keys));
  pp::amp::MshIdentity alice;
  pp::amp::MshIdentity bob;
  alice.ml_dsa_secret_key = std::move(alice_keys->secret_key);
  alice.ml_dsa_public_key = std::move(alice_keys->public_key);
  bob.ml_dsa_secret_key = std::move(bob_keys->secret_key);
  bob.ml_dsa_public_key = std::move(bob_keys->public_key);

  // pp-cpp-amp >= v2.8.0 fails an outbound dial whose authenticated identity is not the dialed
  // PeerId; map the fixture's fixed label to bob's real key (same fix as amp's MeshLinkTest).
  pp::amp::PeerLinkConfig config_a;
  config_a.peer_id_from_identity = [bob_pub = bob.ml_dsa_public_key](const crypto::ByteVector& pk) -> std::string {
    return pk == bob_pub ? "QmBob6" : pp::amp::IdentityPublicKeyFingerprint(pk);
  };
  const std::string alice_on_b = pp::amp::IdentityPublicKeyFingerprint(alice.ml_dsa_public_key); // B's default
  auto stack_a = pp::amp::AmpStack::Create(io_a, clock, {alice, "QmAlice6", config_a});
  auto stack_b = pp::amp::AmpStack::Create(io_b, clock, {bob, "QmBob6", {}});
  ASSERT_TRUE(static_cast<bool>(stack_a));
  ASSERT_TRUE(static_cast<bool>(stack_b));
  pp::amp::AmpRuntime& runtime_a = (*stack_a)->Runtime();
  pp::amp::AmpRuntime& runtime_b = (*stack_b)->Runtime();
  runtime_b.SetAcceptInbound(true);
  runtime_a.Start();
  runtime_b.Start();

  auto bob_ma = pp::amp::FormatAdpMultiaddr(addr_b, "QmBob6");
  ASSERT_TRUE(static_cast<bool>(bob_ma));
  ASSERT_TRUE(static_cast<bool>(runtime_a.RegisterEndpoint("bob", *bob_ma)));

  bool associated = false;
  std::string err;
  runtime_a.EnsureAssociation("bob", [&](pp::amp::LinkRoe result) {
    associated = static_cast<bool>(result);
    if (!associated) {
      err = result.error().message;
    }
  });
  for (size_t i = 0; i < 500 && !(associated && runtime_b.IsConnectedToPeerId(alice_on_b)); ++i) {
    runtime_a.Pump();
    runtime_b.Pump();
    runtime_a.Tick();
    runtime_b.Tick();
  }
  EXPECT_TRUE(associated) << err;
  EXPECT_TRUE(runtime_a.IsConnected("bob"));
  EXPECT_TRUE(runtime_b.IsConnectedToPeerId(alice_on_b)) << "B holds the inbound link";
}

} // namespace
} // namespace pp::mesh
