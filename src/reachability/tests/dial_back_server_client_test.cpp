#include "mesh/reachability/dial_back/client/DialBackClient.h"
#include "mesh/reachability/dial_back/serve/DialBackServer.h"

#include "mesh/reachability/dial_back/DialBackTypes.h"
#include "mesh/testing/mesh_harness_support.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>

#include <array>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

TEST(DialBackServerClientTest, ProbeRoundTripOk) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("seed", harness->ma_b)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint("client", harness->ma_a)));

  DialBackServer seed(*harness->runtime_b, harness->ProbeNodesOnB());
  DialBackClient client(*harness->runtime_a);
  seed.Start();
  client.Start();

  // Seed dials client's advertised ADP listen (ma_a).
  auto probed =
      test::WhilePumping([&] { return client.Probe("seed", {harness->ma_a}, 8000); }, [&] { harness->PumpBoth(); });
  ASSERT_TRUE(static_cast<bool>(probed)) << probed.error().message;
  EXPECT_TRUE(probed->ok) << probed->error;
  EXPECT_EQ(probed->dialed, harness->ma_a);
  EXPECT_TRUE(probed->from_other_socket);
  // The probe dialed from a node of its own: the seed's table has no probe key, and the asker's link to it stands.
  harness->PumpBoth();
  EXPECT_FALSE(harness->runtime_b->GetLinkSnapshot("dialback:probe:" + harness->peer_id_a + ":0").has_endpoint);
  EXPECT_TRUE(harness->runtime_a->IsConnected("seed"));

  client.Stop();
  seed.Stop();
}

// The asker is linked to the seed already. A probe of an address where nothing listens — the asker's own address on
// another port, as behind a NAT that gave the seed's flow a port of its own — is not reached: the seed's own node used
// to answer every target from that link, and told every asker behind a NAT it was reached (v14.4).
TEST(DialBackServerClientTest, AProbeIsNotAnsweredByTheLinkTheAskerAlreadyHas) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("seed", harness->ma_b)));
  DialBackServer seed(*harness->runtime_b, harness->ProbeNodesOnB());
  DialBackClient client(*harness->runtime_a);
  seed.Start();
  client.Start();

  pp::adp::IpEndpoint nowhere = harness->addr_a;
  nowhere.port = static_cast<uint16_t>(harness->addr_a.port + 1);
  auto target = pp::amp::FormatAdpMultiaddr(nowhere, harness->peer_id_a);
  ASSERT_TRUE(static_cast<bool>(target));
  auto probed = test::WhilePumping([&] { return client.Probe("seed", {*target}, 1000); }, [&] { harness->PumpBoth(); });
  ASSERT_TRUE(static_cast<bool>(probed)) << probed.error().message;
  EXPECT_FALSE(probed->ok) << "dialed " << probed->dialed;
  EXPECT_EQ(probed->dialed, *target);
  EXPECT_TRUE(harness->runtime_a->IsConnected("seed")) << "the asker's link to the seed is untouched";

  client.Stop();
  seed.Stop();
}

// A seed stopped mid-probe, its node then gone, frees the probe node. The probe node's pending dial held the walk and
// the walk held the node: only the walk's end broke that, from a task on the seed's lane, which never runs once the
// lane is gone (it leaked the probe node's socket and identity at a seed's shutdown).
TEST(DialBackServerClientTest, ASeedStoppedMidProbeFreesItsProbeNode) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("seed", harness->ma_b)));
  // The probe node, as ProbeNodesOnB makes it, its socket watched.
  std::weak_ptr<pp::adp::MemoryDatagramIo> probe_io;
  auto make_probe_node = [&]() -> pp::Roe<std::unique_ptr<pp::amp::AmpStack>> {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    if (!keys) {
      return keys.error();
    }
    pp::amp::MshIdentity identity;
    identity.ml_dsa_secret_key = std::move(keys->secret_key);
    identity.ml_dsa_public_key = std::move(keys->public_key);
    auto id = test::DeriveTestPeerId(identity.ml_dsa_public_key);
    if (!id) {
      return id.error();
    }
    pp::adp::IpEndpoint at = harness->addr_b;
    at.port = 40000;
    auto io = std::make_shared<pp::adp::MemoryDatagramIo>(harness->hub, at);
    probe_io = io;
    return test::MakeHarnessStack(io, harness->clock, identity, *id);
  };
  auto seed = std::make_unique<DialBackServer>(*harness->runtime_b, make_probe_node);
  DialBackClient client(*harness->runtime_a);
  seed->Start();
  client.Start();

  // Nothing listens where the probe dials: its dial stays pending, up to the probe's deadline.
  pp::adp::IpEndpoint nowhere = harness->addr_a;
  nowhere.port = static_cast<uint16_t>(harness->addr_a.port + 1);
  auto target = pp::amp::FormatAdpMultiaddr(nowhere, harness->peer_id_a);
  ASSERT_TRUE(static_cast<bool>(target));
  client.ProbeAsync("seed", {*target}, [](DialBackClient::ProbeRoe) {}, 15000);
  harness->PumpUntil([&] { return !probe_io.expired(); });
  ASSERT_FALSE(probe_io.expired()) << "the probe node was made";
  for (int i = 0; i < 20; ++i) {
    harness->PumpBoth(); // the dial under way
  }
  ASSERT_FALSE(probe_io.expired()) << "still probing";

  seed->Stop();
  harness->runtime_b = nullptr;
  harness->stack_b.reset(); // the seed's node goes, with its lane's tasks
  EXPECT_TRUE(probe_io.expired()) << "the probe node outlived its seed";
  seed.reset();
  client.Stop();
}

TEST(DialBackServerClientTest, ProbeNotStartedReturnsCodedFailure) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  DialBackClient client(*harness->runtime_a);
  auto probed =
      test::WhilePumping([&] { return client.Probe("seed", {harness->ma_a}, 1000); }, [&] { harness->PumpBoth(); });
  ASSERT_FALSE(static_cast<bool>(probed));
  EXPECT_EQ(probed.error().GetCode(), DialBackClient::Err::NotStarted);
}

TEST(DialBackServerClientTest, WrapLinkFailureMapsCodes) {
  {
    const auto wrapped =
        DialBackClient::WrapLinkFailure(pp::amp::LinkFailure::Of(pp::amp::LinkErr::EndpointNotRegistered, "missing"));
    EXPECT_EQ(wrapped.GetCode(), DialBackClient::Err::EndpointNotRegistered);
    EXPECT_NE(wrapped.message.find("[link:"), std::string::npos);
  }
  {
    const auto wrapped =
        DialBackClient::WrapLinkFailure(pp::amp::LinkFailure::Of(pp::amp::LinkErr::DialTimeout, "slow"));
    EXPECT_EQ(wrapped.GetCode(), DialBackClient::Err::Timeout);
  }
  {
    const auto wrapped =
        DialBackClient::WrapLinkFailure(pp::amp::LinkFailure::Of(pp::amp::LinkErr::ChannelOpenFailed, "mux"));
    EXPECT_EQ(wrapped.GetCode(), DialBackClient::Err::ChannelFailed);
  }
  {
    const auto wrapped =
        DialBackClient::WrapLinkFailure(pp::amp::LinkFailure::Of(pp::amp::LinkErr::AssociationNotReady, "not ready"));
    EXPECT_EQ(wrapped.GetCode(), DialBackClient::Err::LinkFailed);
  }
}

TEST(DialBackServerClientTest, ProbeRejectsNonAdpTarget) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("seed", harness->ma_b)));

  DialBackServer seed(*harness->runtime_b, harness->ProbeNodesOnB());
  DialBackClient client(*harness->runtime_a);
  seed.Start();
  client.Start();

  // ServeProbe filters to ADP targets on the requester's observed host before dialing anything
  // (see ProbeFiltersToObservedHostBeforeCappingTargetCount), so a non-ADP target never reaches
  // the dial walk at all; the filtered set is empty and the probe reports it as such.
  const std::string bad = "/ip4/203.0.113.1/tcp/39999/p2p/" + harness->peer_id_a;
  auto probed = test::WhilePumping([&] { return client.Probe("seed", {bad}, 2000); }, [&] { harness->PumpBoth(); });
  ASSERT_TRUE(static_cast<bool>(probed)) << probed.error().message;
  EXPECT_FALSE(probed->ok);
  EXPECT_NE(probed->error.find("no target_multiaddrs"), std::string::npos) << probed->error;

  client.Stop();
  seed.Stop();
}

TEST(DialBackServerClientTest, ProbeRejectsTargetNotMatchingObservedHost) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("seed", harness->ma_b)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint("client", harness->ma_a)));

  DialBackServer seed(*harness->runtime_b, harness->ProbeNodesOnB());
  DialBackClient client(*harness->runtime_a);
  seed.Start();
  client.Start();

  // A well-formed ADP target whose host is not the client's own observed connection: the seed
  // must not become an open "dial anywhere for anyone" relay for an arbitrary third party.
  // ServeProbe drops it during host filtering (before it ever reaches the dial walk), so the
  // filtered set is empty and the probe reports it as such (see ProbeFiltersToObservedHost...).
  const std::string third_party = "/ip4/203.0.113.9/udp/9999/adp/2/p2p/" + harness->peer_id_a;
  auto probed =
      test::WhilePumping([&] { return client.Probe("seed", {third_party}, 2000); }, [&] { harness->PumpBoth(); });
  ASSERT_TRUE(static_cast<bool>(probed)) << probed.error().message;
  EXPECT_FALSE(probed->ok);
  EXPECT_NE(probed->error.find("no target_multiaddrs"), std::string::npos) << probed->error;

  client.Stop();
  seed.Stop();
}

// A host lists its global IPv6 addresses first, and a phone or a desktop has four or more (temporary ones): they filled
// the cap and its IPv4 address was never tried. The cap takes the families in turn, and the targets are dialed at once:
// the IPv6 ones (unanswered here, as behind a home router's IPv6 firewall) don't hold up the IPv4 one (v14.4).
TEST(DialBackServerClientTest, ManyIpv6TargetsLeaveRoomForTheIpv4One) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("seed", harness->ma_b)));
  DialBackServer seed(*harness->runtime_b, harness->ProbeNodesOnB());
  DialBackClient client(*harness->runtime_a);
  seed.Start();
  client.Start();

  std::vector<std::string> targets;
  for (int i = 0; i < 6; ++i) {
    targets.push_back("/ip6/2001:db8:1::" + std::to_string(10 + i) + "/udp/1000/adp/2/p2p/" + harness->peer_id_a);
  }
  targets.push_back(harness->ma_a);
  auto probed = test::WhilePumping([&] { return client.Probe("seed", targets, 2000); }, [&] { harness->PumpBoth(); });
  ASSERT_TRUE(static_cast<bool>(probed)) << probed.error().message;
  EXPECT_TRUE(probed->ok) << probed->error;
  EXPECT_EQ(probed->dialed, harness->ma_a);

  client.Stop();
  seed.Stop();
}

TEST(DialBackServerClientTest, ProbeFiltersToObservedHostBeforeCappingTargetCount) {
  // Regression: targets must be filtered to the requester's observed host BEFORE capping to
  // kMaxDialBackTargets (4). Capping first would let a requester pad the request with 4+
  // non-matching decoys ahead of the one real (matching) target and have that legitimate
  // target dropped before the host filter ever saw it.
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("seed", harness->ma_b)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint("client", harness->ma_a)));

  DialBackServer seed(*harness->runtime_b, harness->ProbeNodesOnB());
  DialBackClient client(*harness->runtime_a);
  seed.Start();
  client.Start();

  std::vector<std::string> targets;
  for (int i = 0; i < 4; ++i) {
    targets.push_back("/ip4/203.0.113." + std::to_string(9 + i) + "/udp/9999/adp/2/p2p/" + harness->peer_id_a);
  }
  targets.push_back(harness->ma_a); // the one target that matches the client's observed host

  auto probed = test::WhilePumping([&] { return client.Probe("seed", targets, 8000); }, [&] { harness->PumpBoth(); });
  ASSERT_TRUE(static_cast<bool>(probed)) << probed.error().message;
  EXPECT_TRUE(probed->ok) << probed->error;
  EXPECT_EQ(probed->dialed, harness->ma_a);

  client.Stop();
  seed.Stop();
}

pp::adp::IpEndpoint V6(std::initializer_list<uint8_t> bytes) {
  std::array<uint8_t, 16> addr{};
  size_t i = 0;
  for (const uint8_t b : bytes) {
    addr[i++] = b;
  }
  return pp::adp::IpEndpoint::V6(addr, 4001);
}

// Which hosts a seed dials for a requester: its own address (v4), its own /64 (v6 — a SLAAC
// privacy source still vouches for the stable advertised address), or across families only a
// public-routable target. Never a private / loopback / link-local third party.
TEST(DialBackTargetAllowedTest, OwnHostOwnPrefixOrPublicAcrossFamilies) {
  const auto observed_v4 = pp::adp::IpEndpoint::V4(198, 51, 7, 20, 40000);
  EXPECT_TRUE(DialBackTargetAllowed(pp::adp::IpEndpoint::V4(198, 51, 7, 20, 4001), observed_v4)) << "port ignored";
  EXPECT_FALSE(DialBackTargetAllowed(pp::adp::IpEndpoint::V4(198, 51, 7, 21, 4001), observed_v4));
  EXPECT_FALSE(DialBackTargetAllowed(pp::adp::IpEndpoint::V4(8, 8, 8, 8, 4001), observed_v4))
      << "another public v4 host is a third party";

  const auto observed_v6 = V6({0x20, 0x01, 0x48, 0x60, 0x12, 0x34, 0x56, 0x78, 0xaa, 0xbb, 0, 0, 0, 0, 0, 1});
  EXPECT_TRUE(
      DialBackTargetAllowed(V6({0x20, 0x01, 0x48, 0x60, 0x12, 0x34, 0x56, 0x78, 0, 0, 0, 0, 0, 0, 0, 9}), observed_v6))
      << "same /64 (privacy source vs stable address)";
  EXPECT_FALSE(
      DialBackTargetAllowed(V6({0x20, 0x01, 0x48, 0x60, 0x12, 0x34, 0x56, 0x79, 0, 0, 0, 0, 0, 0, 0, 9}), observed_v6))
      << "another /64";

  // Across families: the global v6 targets reach ranks first, while the link runs over v4.
  EXPECT_TRUE(
      DialBackTargetAllowed(V6({0x20, 0x01, 0x48, 0x60, 0x48, 0x60, 0, 0, 0, 0, 0, 0, 0, 0, 0x88, 0x88}), observed_v4));
  EXPECT_FALSE(DialBackTargetAllowed(V6({0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}), observed_v4))
      << "link-local";
  EXPECT_FALSE(DialBackTargetAllowed(V6({0xfd, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}), observed_v4)) << "ULA";
  EXPECT_FALSE(DialBackTargetAllowed(pp::adp::IpEndpoint::V4(10, 0, 0, 1, 4001), observed_v6)) << "private v4";
  EXPECT_TRUE(DialBackTargetAllowed(pp::adp::IpEndpoint::V4(8, 8, 8, 8, 4001), observed_v6));
}

// Review regression: a client whose link to the seed runs over IPv4 still gets its global IPv6
// target dialed (it used to be filtered out, so the client looked unreachable over IPv6).
TEST(DialBackServerClientTest, GlobalV6TargetIsDialedOverAV4Link) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("seed", harness->ma_b)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint("client", harness->ma_a)));

  DialBackServer seed(*harness->runtime_b, harness->ProbeNodesOnB());
  DialBackClient client(*harness->runtime_a);
  seed.Start();
  client.Start();

  const std::string global_v6 = "/ip6/2001:4860:4860::8888/udp/9999/adp/2/p2p/" + harness->peer_id_a;
  auto probed =
      test::WhilePumping([&] { return client.Probe("seed", {global_v6}, 2000); }, [&] { harness->PumpBoth(); });
  ASSERT_TRUE(static_cast<bool>(probed)) << probed.error().message;
  // Nothing answers at that address in the harness, so the dial itself fails — but the seed tried
  // it (it was not dropped by the host filter as "no target_multiaddrs").
  EXPECT_EQ(probed->error.find("no target_multiaddrs"), std::string::npos) << probed->error;
  EXPECT_EQ(probed->dialed, global_v6);

  client.Stop();
  seed.Stop();
}

} // namespace
} // namespace pp::mesh
