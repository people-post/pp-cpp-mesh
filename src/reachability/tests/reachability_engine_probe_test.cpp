// The reachability probe against a seed the mesh is already linked to.
#include "mesh/reachability/ReachabilityEngine.h"
#include "mesh/reachability/dial_back/client/DialBackClient.h"
#include "mesh/reachability/dial_back/serve/DialBackServer.h"

#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>

namespace pp::mesh {
namespace {

// The probe dials the seed under its PeerId — the key the rest of the mesh uses — so it rides the
// link that is already up instead of opening a second one that would drop it.
TEST(ReachabilityEngineProbeTest, ItUsesTheLinkToTheSeedThatIsAlreadyUp) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_b, h->ma_b)));

  DialBackServer seed(*h->runtime_b, h->ProbeNodesOnB());
  DialBackClient dial_back(*h->runtime_a);
  seed.Start();
  dial_back.Start();

  bool linked = false;
  h->runtime_a->EnsureAssociation(h->peer_id_b, [&](pp::amp::LinkRoe link) { linked = bool(link); });
  h->PumpUntil([&]() { return linked; });
  ASSERT_TRUE(linked);
  const pp::amp::LinkHandle before = h->runtime_a->SnapshotByPeerId(h->peer_id_b).handle;

  ReachabilityEngine engine;
  AmpReachabilityProbeDeps deps;
  deps.links = h->runtime_a;
  deps.dial_back = &dial_back;
  deps.amp_listen_multiaddr = h->ma_a;
  deps.local_peer_id = h->peer_id_a;
  deps.bootstrap_peers = {h->ma_b};
  engine.StartProbe(deps); // the harness drives the lane here until the probe is done
  h->PumpUntil([&] { return !engine.IsProbing(); }, 20000);
  ASSERT_FALSE(engine.IsProbing());

  EXPECT_TRUE(engine.Snapshot().signals.seed_dial_ok) << engine.Snapshot().signals.seed_dial_error;
  EXPECT_FALSE(h->runtime_a->GetLinkSnapshot("reachability:seed").has_endpoint) << "no second key for the seed";
  h->PumpBoth();
  EXPECT_TRUE(h->runtime_a->IsConnectedToPeerId(h->peer_id_b));
  EXPECT_TRUE(h->runtime_a->SnapshotByPeerId(h->peer_id_b).handle == before) << "the same link, not a replacement";

  dial_back.Stop();
  seed.Stop();
}

// A seed the dial book holds only an address booked behind for (appended, v16.37) has no address of its own: the probe
// registers the configured one and dials the seed there.
TEST(ReachabilityEngineProbeTest, ASeedBookedAloneIsDialledAtItsConfiguredAddress) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  pp::adp::IpEndpoint dead = h->addr_b;
  dead.port = static_cast<uint16_t>(dead.port + 1);
  ASSERT_TRUE(
      h->runtime_a->AppendEndpoint(h->peer_id_b, *pp::amp::FormatAdpMultiaddr(dead, h->peer_id_b)).valueOr(false));

  DialBackServer seed(*h->runtime_b, h->ProbeNodesOnB());
  DialBackClient dial_back(*h->runtime_a);
  seed.Start();
  dial_back.Start();
  ReachabilityEngine engine;
  AmpReachabilityProbeDeps deps;
  deps.links = h->runtime_a;
  deps.dial_back = &dial_back;
  deps.amp_listen_multiaddr = h->ma_a;
  deps.local_peer_id = h->peer_id_a;
  deps.bootstrap_peers = {h->ma_b};
  engine.StartProbe(deps);
  h->PumpUntil([&] { return !engine.IsProbing(); }, 20000);
  ASSERT_FALSE(engine.IsProbing());
  EXPECT_TRUE(engine.Snapshot().signals.seed_dial_ok) << engine.Snapshot().signals.seed_dial_error;
  EXPECT_EQ(h->runtime_a->HeldMultiaddr(h->peer_id_b), h->ma_b) << "registered as the seed's own";

  dial_back.Stop();
  seed.Stop();
}

// projects/home-reach HR001–HR003: not reached at its own address, the host maps on its router and asks again for the
// mapped address; a mapping nobody outside can reach (a private external address) ends unreachable, saying why.
TEST(ReachabilityEngineProbeTest, ItClimbsToTheMappedRungAndSaysWhyNot) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_b, h->ma_b)));
  // The seed answers no dial-back (its server is not started): the direct round fails.
  DialBackClient dial_back(*h->runtime_a);
  dial_back.Start();
  const auto port = UdpPortFromMultiaddr(h->ma_a);
  ASSERT_TRUE(port);

  int asked = 0;
  uint16_t asked_port = 0;
  ReachabilityEngine engine;
  AmpReachabilityProbeDeps deps;
  deps.links = h->runtime_a;
  deps.dial_back = &dial_back;
  deps.amp_listen_multiaddr = h->ma_a;
  deps.local_peer_id = h->peer_id_a;
  deps.bootstrap_peers = {h->ma_b};
  deps.router_mapping = true;
  deps.map_router = [&](uint16_t mapped_port, const std::string&, uint32_t lifetime_s, uint16_t) {
    ++asked;
    asked_port = mapped_port;
    RouterMappingSignals signals;
    signals.tried = true;
    signals.protocol = RouterMappingProtocol::Pcp;
    signals.external_ip = "192.168.0.7"; // a router behind another router
    signals.external_port = mapped_port;
    signals.lifetime_s = lifetime_s / 4;
    return signals;
  };
  engine.StartProbe(deps);
  h->PumpUntil([&] { return !engine.IsProbing(); }, 30000);
  ASSERT_FALSE(engine.IsProbing());

  const ReachabilitySnapshot snap = engine.Snapshot();
  EXPECT_TRUE(snap.signals.seed_dial_ok) << snap.signals.seed_dial_error;
  EXPECT_FALSE(snap.signals.dial_back_ok);
  EXPECT_EQ(asked, 1);
  EXPECT_EQ(asked_port, *port);
  EXPECT_EQ(snap.signals.mapping.protocol, RouterMappingProtocol::Pcp);
  EXPECT_EQ(snap.verdict.path, ReachPath::Unreachable);
  EXPECT_EQ(snap.verdict.reason, ReachReason::DoubleNat);
  EXPECT_EQ(snap.verdict.basis, ReachBasis::Probed) << "a helper's dial-back decided it";
  EXPECT_EQ(snap.verdict.evidence_at_ms, 0) << "no evidence of reach";
  EXPECT_TRUE(snap.unverified_mapping.empty()) << "checked, and nobody got in: no hint";
  EXPECT_EQ(engine.NextClimbIn(), std::chrono::seconds(7200 / 4 / 2)); // renew before half the granted lifetime
  EXPECT_NE(engine.FormatOpsStatusJson().find("\"reason\":\"double_nat\""), std::string::npos)
      << engine.FormatOpsStatusJson();

  // The relayed rung (HR004): parked, the verdict names the relays; told so once, not at each same report.
  int updates = 0;
  engine.SetOnUpdated([&] { ++updates; });
  engine.SetRelayPark({{"R1", "R2"}, true});
  EXPECT_EQ(engine.Snapshot().verdict.path, ReachPath::Relayed);
  EXPECT_EQ(engine.Snapshot().verdict.relays, (std::vector<std::string>{"R1", "R2"}));
  EXPECT_EQ(engine.Snapshot().verdict.reason, ReachReason::DoubleNat);
  EXPECT_EQ(engine.Snapshot().verdict.basis, ReachBasis::Probed);
  EXPECT_NE(engine.FormatOpsStatusJson().find("\"relays\":[\"R1\",\"R2\"]"), std::string::npos)
      << engine.FormatOpsStatusJson();
  engine.SetRelayPark({{"R1", "R2"}, true});
  EXPECT_EQ(updates, 1);
  engine.SetRelayPark({{}, true}); // the park lost: unreachable, no node would have it
  EXPECT_EQ(engine.Snapshot().verdict.path, ReachPath::Unreachable);
  EXPECT_EQ(engine.Snapshot().verdict.reason, ReachReason::NoPublicNode);
  EXPECT_EQ(updates, 2);

  dial_back.Stop();
}

// v14.6.0: a climb with no helper to probe from still maps the router, and judges by what is configured: no address,
// `unknown` (no_inbound_seen, nobody checked — not unreachable, not blocked); a configured public address, `direct` by
// configuration with no evidence from outside (0, never the climb's time). The mapping nobody verified is a hint only.
TEST(ReachabilityEngineProbeTest, WithNoHelperItMapsAnywayAndJudgesByConfiguration) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  DialBackClient dial_back(*h->runtime_a);
  dial_back.Start();
  int asked = 0;
  ReachabilityEngine engine;
  AmpReachabilityProbeDeps deps;
  deps.links = h->runtime_a;
  deps.dial_back = &dial_back;
  deps.amp_listen_multiaddr = h->ma_a;
  deps.local_peer_id = h->peer_id_a;
  deps.router_mapping = true; // no bootstrap_peers: no helper
  deps.map_router = [&](uint16_t mapped_port, const std::string&, uint32_t lifetime_s, uint16_t) {
    ++asked;
    RouterMappingSignals signals;
    signals.tried = true;
    signals.protocol = RouterMappingProtocol::Pcp;
    signals.external_ip = "52.1.2.3";
    signals.external_port = mapped_port;
    signals.lifetime_s = lifetime_s;
    return signals;
  };
  const auto climb = [&] {
    engine.StartProbe(deps);
    h->PumpUntil([&] { return !engine.IsProbing(); }, 10000);
    EXPECT_FALSE(engine.IsProbing());
    return engine.Snapshot();
  };

  const ReachabilitySnapshot unknown = climb();
  EXPECT_EQ(asked, 1) << "mapped with no helper";
  EXPECT_EQ(unknown.status, ReachabilityStatus::Unknown) << "never Blocked: nobody checked";
  EXPECT_EQ(unknown.verdict.path, ReachPath::Unknown);
  EXPECT_EQ(unknown.verdict.reason, ReachReason::NoInboundSeen);
  EXPECT_EQ(unknown.verdict.basis, ReachBasis::None);
  EXPECT_NE(unknown.unverified_mapping.find("/ip4/52.1.2.3/udp/"), std::string::npos) << unknown.unverified_mapping;
  EXPECT_TRUE(unknown.verdict.address.empty()) << "a mapping nobody verified is never the verdict's";
  EXPECT_NE(engine.FormatOpsStatusJson().find("\"reason\":\"no_inbound_seen\""), std::string::npos)
      << engine.FormatOpsStatusJson();

  deps.advertised_multiaddrs = {"/ip4/52.9.9.9/udp/4001/adp/2"};
  const ReachabilitySnapshot configured = climb();
  EXPECT_EQ(asked, 2);
  EXPECT_EQ(configured.status, ReachabilityStatus::Reachable);
  EXPECT_EQ(configured.verdict.path, ReachPath::Direct);
  EXPECT_EQ(configured.verdict.basis, ReachBasis::Configured);
  EXPECT_EQ(configured.verdict.reason, ReachReason::None);
  EXPECT_EQ(configured.verdict.address.rfind("/ip4/52.9.9.9/udp/4001/adp/2", 0), 0u) << configured.verdict.address;
  EXPECT_EQ(configured.verdict.evidence_at_ms, 0) << "no evidence from outside yet; never the climb's time";
  const std::string json = engine.FormatOpsStatusJson();
  EXPECT_NE(json.find("\"basis\":\"configured\""), std::string::npos) << json;
  EXPECT_NE(json.find("\"evidence_at_ms\":0"), std::string::npos) << json;
  EXPECT_NE(json.find("\"unverified_mapping\""), std::string::npos) << json;

  deps.router_mapping = false;
  const ReachabilitySnapshot unmapped = climb();
  EXPECT_EQ(asked, 2) << "a host that does not map is not mapped";
  EXPECT_TRUE(unmapped.unverified_mapping.empty());
  EXPECT_EQ(unmapped.verdict.basis, ReachBasis::Configured);
  dial_back.Stop();
}

// v14.6.0 (NS018): which links are an outsider's unasked one — evidence of reach with no probe.
TEST(ReachabilityEngineProbeTest, OnlyAnUnaskedDirectLinkFromOutsideCounts) {
  pp::amp::LinkEvent event;
  event.kind = pp::amp::LinkEvent::Kind::Connected;
  event.transport = pp::amp::TransportClass::Adp;
  event.path_kind = pp::amp::LinkPathKind::Direct;
  event.outbound = false;
  event.unasked = true;
  event.remote = pp::adp::IpEndpoint::V4(52, 1, 2, 3, 4001);
  EXPECT_TRUE(ReachabilityEngine::IsUnaskedOutsideLink(event));

  auto with = [&](auto edit) {
    pp::amp::LinkEvent e = event;
    edit(e);
    return ReachabilityEngine::IsUnaskedOutsideLink(e);
  };
  EXPECT_FALSE(with([](auto& e) { e.unasked = false; })) << "an answer to something this host sent";
  EXPECT_FALSE(with([](auto& e) { e.outbound = true; }));
  EXPECT_FALSE(with([](auto& e) { e.path_kind = pp::amp::LinkPathKind::Punched; })) << "a punch is asked for";
  EXPECT_FALSE(with([](auto& e) { e.path_kind = pp::amp::LinkPathKind::Carrier; })) << "a relayed (carrier) link";
  EXPECT_FALSE(with([](auto& e) { e.remote = pp::adp::IpEndpoint::V4(192, 168, 1, 20, 4001); })) << "the home network";
  EXPECT_FALSE(with([](auto& e) { e.remote = pp::adp::IpEndpoint::V4(100, 64, 0, 9, 4001); })) << "a carrier NAT";
  EXPECT_FALSE(with([](auto& e) { e.kind = pp::amp::LinkEvent::Kind::Dropped; }));
  EXPECT_FALSE(with([](auto& e) { e.remote.reset(); }));
}

// v14.6.0 (NS018): an unasked link from outside is evidence of reach. A host not yet direct climbs at once and asks no
// helper: `direct`, basis `seen`, its evidence time the link's. While it is fresh, a climb asks no helper either, even
// with one configured.
TEST(ReachabilityEngineProbeTest, AnUnaskedLinkFromOutsideIsReachWithNoProbe) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  DialBackClient dial_back(*h->runtime_a);
  dial_back.Start();
  ReachabilityEngine engine;
  AmpReachabilityProbeDeps deps;
  deps.links = h->runtime_a;
  deps.dial_back = &dial_back;
  deps.amp_listen_multiaddr = h->ma_a;
  deps.local_peer_id = h->peer_id_a;
  engine.StartProbe(deps); // no helper, no address: unknown
  h->PumpUntil([&] { return !engine.IsProbing(); }, 10000);
  ASSERT_EQ(engine.Snapshot().verdict.reason, ReachReason::NoInboundSeen);

  const int64_t before = ReachWallMsNow();
  engine.NoteUnaskedInbound();
  h->PumpUntil([&] { return engine.Snapshot().verdict.path == ReachPath::Direct && !engine.IsProbing(); }, 10000);
  ReachabilitySnapshot seen = engine.Snapshot();
  EXPECT_EQ(seen.verdict.path, ReachPath::Direct) << "climbed at once";
  EXPECT_EQ(seen.verdict.basis, ReachBasis::Seen);
  EXPECT_GE(seen.verdict.evidence_at_ms, before);
  EXPECT_EQ(seen.status, ReachabilityStatus::Reachable);

  // A helper configured now is not asked while the evidence is fresh.
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_b, h->ma_b)));
  deps.bootstrap_peers = {h->ma_b};
  engine.StartProbe(deps);
  h->PumpUntil([&] { return !engine.IsProbing(); }, 10000);
  seen = engine.Snapshot();
  EXPECT_EQ(seen.verdict.basis, ReachBasis::Seen);
  EXPECT_FALSE(seen.signals.seed_dial_ok) << "no helper asked";
  EXPECT_FALSE(h->runtime_a->IsConnectedToPeerId(h->peer_id_b));
  EXPECT_NE(engine.FormatOpsStatusJson().find("\"basis\":\"seen\""), std::string::npos) << engine.FormatOpsStatusJson();
  dial_back.Stop();
}

} // namespace
} // namespace pp::mesh
