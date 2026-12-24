#include "mesh/types/AddressDisclosure.h"
#include "mesh/host/MeshHostInternal.h"
#include "amp/L1/Clock.h"
#include "amp/L1/LossyDatagramIo.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/link/LinkEvents.h"
#include "crypto/MlDsa.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "mesh/testing/mesh_harness_support.h"
#include "mesh/l4/media_relay/client/MediaRelayClientCoordinator.h"
#include "mesh/l4/media_relay/serve/MediaRelayServer.h"
#include "mesh/l4/circuit/client/CircuitClientCoordinator.h"
#include "mesh/l4/circuit/serve/CircuitRelayServer.h"
#include "mesh/host/LocalNetworkChange.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/reach/PeerReachRecord.h"
#include "mesh/host/MeshHost.h"
#include "common/metrics/MetricsRegistry.h"
#include "mesh/connectivity/MeshMediaRelay.h"
#include "crypto/PeerId.h"

#include <gtest/gtest.h>
#include <optional>

#include <algorithm>
#include <sodium.h>
namespace pp::mesh {
namespace {

std::unique_ptr<pp::amp::AmpStack> MakeTestAmpStack(const std::shared_ptr<pp::adp::Clock>& clock,
                                                    const std::shared_ptr<pp::adp::DatagramIo>& io,
                                                    std::string* peer_id_out) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  if (!keys) {
    return nullptr;
  }
  pp::amp::MshIdentity identity;
  identity.ml_dsa_secret_key = std::move(keys->secret_key);
  identity.ml_dsa_public_key = std::move(keys->public_key);
  auto peer_id = crypto::PeerIdFromMlDsaPublicKey(identity.ml_dsa_public_key);
  if (!peer_id) {
    return nullptr;
  }
  *peer_id_out = *peer_id;

  pp::amp::AmpStack::Config cfg;
  cfg.identity = std::move(identity);
  cfg.local_peer_id = *peer_id;
  cfg.link_config = pp::mesh::test::AmpMeshTestLinkConfig();

  auto stack = pp::amp::AmpStack::Create(io, clock, cfg);
  if (!stack) {
    return nullptr;
  }
  return std::move(*stack);
}

TEST(MeshHostAmpTest, AttachAmpStackParallelNoMeshHost) {
  ASSERT_GE(sodium_init(), 0);

  auto clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  auto hub = pp::adp::MemoryDatagramIo::MakeHub();
  const auto addr = pp::adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
  auto io = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr);

  std::string peer_id;
  auto stack = MakeTestAmpStack(clock, io, &peer_id);
  ASSERT_NE(stack, nullptr);
  auto ma = pp::amp::FormatAdpMultiaddr(addr, peer_id);
  ASSERT_TRUE(static_cast<bool>(ma));

  MeshHost host{MeshExecutors{}, MetricsRegistry::Global()}; // manual drive: L4 work inline
  ASSERT_TRUE(static_cast<bool>(MeshHostInternal::AttachAmpStack(host, std::move(stack), *ma)));
  ASSERT_NE(MeshHostInternal::Amp(host), nullptr);
  EXPECT_TRUE(MeshHostInternal::Amp(host)->IsStarted());
  EXPECT_EQ(host.AmpListenMultiaddr(), *ma);
  EXPECT_EQ(MeshHostInternal::Amp(host)->Runtime().LocalCapability().listen_multiaddrs, std::vector<std::string>{*ma});
  ASSERT_NE(MeshHostInternal::AmpCircuitClient(host), nullptr);
  EXPECT_EQ(MeshHostInternal::AmpCircuitServer(host), nullptr) << "it serves no circuit relay: no server (MB006)";
  ASSERT_NE(MeshHostInternal::AmpMediaRelayServer(host), nullptr) << "a device's own in-call hop";
  ASSERT_NE(MeshHostInternal::AmpMediaRelayClientCoord(host), nullptr);
  EXPECT_TRUE(MeshHostInternal::AmpCircuitClient(host)->IsStarted());
  // Serving it builds it: started, and taking work.
  ASSERT_TRUE(host.SetCircuitRelayServeInbound(true));
  ASSERT_NE(MeshHostInternal::AmpCircuitServer(host), nullptr);
  EXPECT_TRUE(MeshHostInternal::AmpCircuitServer(host)->IsStarted());
  EXPECT_TRUE(host.Serving().circuit_relay);
  ASSERT_TRUE(host.SetCircuitRelayServeInbound(false));
  EXPECT_NE(MeshHostInternal::AmpCircuitServer(host), nullptr) << "turned off, it stays: its circuits finish";
  EXPECT_FALSE(host.Serving().circuit_relay);
  EXPECT_TRUE(MeshHostInternal::AmpMediaRelayServer(host)->IsStarted());
  EXPECT_TRUE(MeshHostInternal::AmpMediaRelayClientCoord(host)->IsStarted());
  ASSERT_NE(MeshHostInternal::AmpCircuitHops(host), nullptr);

  host.Tick();
  host.Stop();
  EXPECT_EQ(MeshHostInternal::Amp(host), nullptr);
  EXPECT_EQ(MeshHostInternal::AmpCircuitClient(host), nullptr);
  EXPECT_EQ(MeshHostInternal::AmpCircuitServer(host), nullptr);
  EXPECT_EQ(MeshHostInternal::AmpMediaRelayServer(host), nullptr);
  EXPECT_EQ(MeshHostInternal::AmpMediaRelayClientCoord(host), nullptr);
  EXPECT_EQ(MeshHostInternal::AmpCircuitHops(host), nullptr);
  EXPECT_TRUE(host.AmpListenMultiaddr().empty());
}

TEST(MeshHostAmpTest, AmpL4CoordinatorsShareIoTickWithoutOverwrite) {
  ASSERT_GE(sodium_init(), 0);

  auto clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  auto hub = pp::adp::MemoryDatagramIo::MakeHub();
  const auto addr = pp::adp::IpEndpoint::V4(10, 0, 0, 2, 1001);
  auto io = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr);

  std::string peer_id;
  auto stack = MakeTestAmpStack(clock, io, &peer_id);
  ASSERT_NE(stack, nullptr);
  auto ma = pp::amp::FormatAdpMultiaddr(addr, peer_id);
  ASSERT_TRUE(static_cast<bool>(ma));

  MeshHost host{MeshExecutors{}, MetricsRegistry::Global()}; // manual drive: L4 work inline
  ASSERT_TRUE(static_cast<bool>(MeshHostInternal::AttachAmpStack(host, std::move(stack), *ma)));
  ASSERT_NE(MeshHostInternal::AmpCircuitClient(host), nullptr);
  ASSERT_NE(MeshHostInternal::AmpMediaRelayServer(host), nullptr);

  MeshHostInternal::AmpCircuitClient(host)->Start();
  MeshHostInternal::AmpMediaRelayServer(host)->Start();
  EXPECT_TRUE(MeshHostInternal::AmpCircuitClient(host)->IsStarted());
  EXPECT_TRUE(MeshHostInternal::AmpMediaRelayServer(host)->IsStarted());

  // Both deadline ticks must remain registered (AddIoTick multiplex).
  host.Tick();
  EXPECT_TRUE(MeshHostInternal::AmpCircuitClient(host)->IsStarted());
  EXPECT_TRUE(MeshHostInternal::AmpMediaRelayServer(host)->IsStarted());

  MeshHostInternal::AmpCircuitClient(host)->Stop();
  host.Tick();
  EXPECT_FALSE(MeshHostInternal::AmpCircuitClient(host)->IsStarted());
  EXPECT_TRUE(MeshHostInternal::AmpMediaRelayServer(host)->IsStarted());

  host.Stop();
}

// Connectivity needs Amp, not the media_relay client: with that client coordinator stopped, the dial
// registry still gets the Amp links and circuit reach is still built; only the media relay is out.
TEST(MeshHostAmpTest, ConnectivityWiresOnAmpWithoutTheMediaRelayClient) {
  ASSERT_GE(sodium_init(), 0);

  auto clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  auto hub = pp::adp::MemoryDatagramIo::MakeHub();
  const auto addr = pp::adp::IpEndpoint::V4(10, 0, 0, 3, 1002);
  auto io = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr);

  std::string peer_id;
  auto stack = MakeTestAmpStack(clock, io, &peer_id);
  ASSERT_NE(stack, nullptr);
  auto ma = pp::amp::FormatAdpMultiaddr(addr, peer_id);
  ASSERT_TRUE(static_cast<bool>(ma));

  MeshHost host{MeshExecutors{}, MetricsRegistry::Global()}; // manual drive: L4 work inline
  ASSERT_TRUE(static_cast<bool>(MeshHostInternal::AttachAmpStack(host, std::move(stack), *ma)));
  ASSERT_NE(MeshHostInternal::AmpMediaRelayClientCoord(host), nullptr);
  MeshHostInternal::AmpMediaRelayClientCoord(host)->Stop();
  {
    MeshConnectivity connectivity;
    MeshMediaRelay media_relay(connectivity);
    MeshConnectivityDeps deps;
    deps.mesh = [&host]() { return &host; };
    connectivity.SetDeps(std::move(deps));
    connectivity.Wire();
    media_relay.Wire();

    ASSERT_NE(connectivity.Dial(), nullptr);
    const std::string peer_ma = "/ip4/203.0.113.9/udp/4001/adp/2/p2p/12D3KooWConnectivityPeer";
    EXPECT_TRUE(connectivity.Dial()->RegisterEndpoint("12D3KooWConnectivityPeer", peer_ma))
        << "the dial registry has the Amp links";
    EXPECT_NE(connectivity.CircuitReach(), nullptr) << "circuit reach needs only the circuit client";
    EXPECT_FALSE(media_relay.AmpRelayAvailable());
    EXPECT_EQ(media_relay.RelayClient(), nullptr);

    media_relay.Clear();
    connectivity.Clear();
  }
  host.Stop();
}

// Host A with a hot link to B; B then goes silent (its sends are dropped).
struct SilentPeerFixture {
  std::shared_ptr<pp::adp::VirtualClock> clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub = pp::adp::MemoryDatagramIo::MakeHub();
  std::shared_ptr<pp::adp::LossyDatagramIo> io_b;
  std::unique_ptr<pp::amp::AmpStack> stack_b;
  MetricsRegistry metrics;                 // this host's own: only its link shows
  MeshHost host{MeshExecutors{}, metrics}; // manual drive: L4 work inline
  std::vector<pp::amp::LinkEvent> events;
  /** Runs once the host has its Amp stack, before the link to B comes up. */
  std::function<void()> after_attach;
  std::string peer_b;

  void SetUp() {
    const auto addr_a = pp::adp::IpEndpoint::V4(10, 0, 1, 1, 1000);
    const auto addr_b = pp::adp::IpEndpoint::V4(10, 0, 1, 2, 2000);
    io_b = std::make_shared<pp::adp::LossyDatagramIo>(std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_b));
    std::string peer_a;
    auto stack_a = MakeTestAmpStack(clock, std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_a), &peer_a);
    stack_b = MakeTestAmpStack(clock, io_b, &peer_b);
    ASSERT_TRUE(stack_a && stack_b);
    stack_b->Runtime().SetAcceptInbound(true);
    stack_b->Start();
    auto ma_a = pp::amp::FormatAdpMultiaddr(addr_a, peer_a);
    auto ma_b = pp::amp::FormatAdpMultiaddr(addr_b, peer_b);
    ASSERT_TRUE(ma_a && ma_b);
    ASSERT_TRUE(static_cast<bool>(MeshHostInternal::AttachAmpStack(host, std::move(stack_a), *ma_a)));
    if (after_attach) {
      after_attach();
    }
    auto& links = MeshHostInternal::Amp(host)->Runtime();
    links.AddLinkEventListener([this](const pp::amp::LinkEvent& event) { events.push_back(event); });
    ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint("b", *ma_b)));
    bool connected = false;
    links.EnsureAssociation("b", [&](pp::amp::LinkRoe r) { connected = static_cast<bool>(r); });
    Run(200, 10);
    ASSERT_TRUE(connected);
    links.MarkHot("b"); // hot: its liveness window is far longer than the test
    Run(10, 100);
    io_b->SetDropRate(1.0);
  }

  void Run(const int rounds, const int64_t step_ms) {
    for (int i = 0; i < rounds; ++i) {
      clock->Advance(step_ms);
      host.Tick();
      stack_b->Runtime().Drive();
    }
  }

  bool Dropped(const pp::amp::LinkDropReason reason) const {
    for (const auto& event : events) {
      if (event.kind == pp::amp::LinkEvent::Kind::Dropped && event.reason == reason) {
        return true;
      }
    }
    return false;
  }
};

// After a network change the host's link to a peer that no longer answers is gone within Amp's 2 s grace — not after
// the hot link's liveness window.
TEST(MeshHostAmpTest, NetworkChangeEvictsADeadLinkFast) {
  ASSERT_GE(sodium_init(), 0);
  SilentPeerFixture f;
  f.SetUp();
  if (::testing::Test::HasFatalFailure()) {
    return;
  }
  // node-monitoring M2: the drop shows in the operator counters, by reason, as a live link.
  auto& drops = f.metrics.Counter("pp_link_drops_total", "Amp links dropped, by reason; stage=attempt never connected.",
                                  {{"reason", "network-changed"}, {"stage", "connected"}});
  f.host.OnLocalNetworkChanged(LocalNetworkChange{true, true, true});
  f.Run(30, 100); // 3 s
  EXPECT_TRUE(f.Dropped(pp::amp::LinkDropReason::NetworkChanged));
  EXPECT_FALSE(MeshHostInternal::Amp(f.host)->Runtime().SnapshotByDialKey("b").handle.valid());
  EXPECT_EQ(drops.Value(), 1u);
  // The link's reliable handshake was acked: round trips reached the histogram (M2 amp stats).
  const auto rtt =
      f.metrics
          .Histogram("pp_amp_rtt_seconds", "Amp round trips (acks of never-retransmitted reliable packets).",
                     {0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1, 2.5})
          .Read();
  EXPECT_GT(rtt.count, 0u);
  EXPECT_GT(MeshHostInternal::Amp(f.host)->Runtime().DatagramStats().tx_datagrams, 0u);
  f.host.Stop();
}

// docs/PEER_REACH.md § 4: the connectivity's record follows the peer — Live when the link comes up,
// Down (keepalive lost) when a kept-alive link goes silent, Unknown again on another network.
TEST(MeshHostAmpTest, TheReachRecordFollowsAPeerUpAndGone) {
  ASSERT_GE(sodium_init(), 0);
  SilentPeerFixture f;
  MeshConnectivity connectivity;
  f.after_attach = [&]() {
    MeshConnectivityDeps deps;
    deps.mesh = [&f]() { return &f.host; };
    connectivity.SetDeps(std::move(deps));
    connectivity.Wire();
  };
  f.SetUp();
  if (::testing::Test::HasFatalFailure()) {
    return;
  }
  f.Run(5, 10); // link events are posted
  const PeerReachRecord& record = connectivity.ReachRecord();
  EXPECT_EQ(record.Facts(f.peer_b, connectivity.NetworkGeneration()).state, PeerReachState::Live);
  EXPECT_EQ(record.Facts(f.peer_b, connectivity.NetworkGeneration()).last_ok_path, PeerLinkKind::Direct);

  // B went silent in SetUp: the hot link's liveness window runs out.
  for (int i = 0; i < 1200 && !f.Dropped(pp::amp::LinkDropReason::ConnectionDead); ++i) {
    f.Run(1, 100);
  }
  ASSERT_TRUE(f.Dropped(pp::amp::LinkDropReason::ConnectionDead));
  f.Run(5, 10);
  const PeerReachFacts gone = record.Facts(f.peer_b, connectivity.NetworkGeneration());
  EXPECT_EQ(gone.state, PeerReachState::Down);
  EXPECT_EQ(gone.last_failure, PeerReachFailure::KeepaliveLost);
  EXPECT_FALSE(record.MayDial(f.peer_b, PeerReachRecord::NowMs(), connectivity.NetworkGeneration()));

  f.host.OnLocalNetworkChanged(LocalNetworkChange{true, true, true});
  EXPECT_EQ(record.Facts(f.peer_b, connectivity.NetworkGeneration()).state, PeerReachState::Unknown)
      << "judged on the old network";
  connectivity.Clear();
  f.host.Stop();
}

// docs/PEER_REACH.md § 8: a link that still reads Connected to a peer that is gone, asked to prove it
// is alive, is evicted within the grace — and the record holds the peer down before the caller hears.
TEST(MeshHostAmpTest, VerifyingASilentLinkMarksThePeerDownFirst) {
  ASSERT_GE(sodium_init(), 0);
  SilentPeerFixture f;
  MeshConnectivity connectivity;
  f.after_attach = [&]() {
    MeshConnectivityDeps deps;
    deps.mesh = [&f]() { return &f.host; };
    connectivity.SetDeps(std::move(deps));
    connectivity.Wire();
  };
  f.SetUp();
  if (::testing::Test::HasFatalFailure()) {
    return;
  }
  f.Run(5, 10);
  auto chat = MeshHostInternal::ChatDeps(f.host);
  ASSERT_TRUE(chat.has_value());
  ASSERT_TRUE(chat->links.IsConnected(f.peer_b)) << "B went silent, but its hot link still reads Connected";

  std::optional<bool> alive;
  std::optional<PeerReachState> state_when_answered;
  chat->links.VerifyLink(f.peer_b, std::chrono::milliseconds(0), [&](bool ok) {
    alive = ok;
    state_when_answered = connectivity.ReachFacts(f.peer_b).state;
  });
  for (int i = 0; i < 40 && !alive; ++i) {
    f.Run(1, 100);
  }
  ASSERT_TRUE(alive.has_value()) << "answered within the grace";
  EXPECT_FALSE(*alive);
  EXPECT_TRUE(f.Dropped(pp::amp::LinkDropReason::Unresponsive));
  EXPECT_EQ(state_when_answered, PeerReachState::Down);
  connectivity.Clear();
  f.host.Stop();
}

// A host whose audience leaves a peer out does not hand it our listen addresses in the ch0 capability when a link comes
// up (it still learns our PeerId and protocols).
TEST(MeshHostAmpTest, Ch0CapabilityKeepsOurAddressesFromAPeerOutsideTheAudience) {
  ASSERT_GE(sodium_init(), 0);
  auto clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  auto hub = pp::adp::MemoryDatagramIo::MakeHub();
  const auto addr_a = pp::adp::IpEndpoint::V4(10, 0, 2, 1, 1000);
  const auto addr_b = pp::adp::IpEndpoint::V4(10, 0, 2, 2, 2000);
  std::string peer_a;
  std::string peer_b;
  auto stack_a = MakeTestAmpStack(clock, std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_a), &peer_a);
  auto stack_b = MakeTestAmpStack(clock, std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_b), &peer_b);
  ASSERT_TRUE(stack_a && stack_b);
  stack_b->Runtime().SetAcceptInbound(true);
  stack_b->Start();
  auto ma_a = pp::amp::FormatAdpMultiaddr(addr_a, peer_a);
  auto ma_b = pp::amp::FormatAdpMultiaddr(addr_b, peer_b);
  ASSERT_TRUE(ma_a && ma_b);

  AddressDisclosureGate gate;
  AddressDisclosurePolicy contacts_only;
  contacts_only.audience = DirectAudience::Contacts; // B is not a contact
  gate.Publish(contacts_only);
  MeshHost host{MeshExecutors{}, MetricsRegistry::Global()}; // manual drive: L4 work inline
  host.SetAddressDisclosure(&gate);
  ASSERT_TRUE(static_cast<bool>(MeshHostInternal::AttachAmpStack(host, std::move(stack_a), *ma_a)));
  auto& links = MeshHostInternal::Amp(host)->Runtime();
  ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint("b", *ma_b)));
  bool connected = false;
  links.EnsureAssociation("b", [&](pp::amp::LinkRoe r) { connected = static_cast<bool>(r); });
  std::optional<pp::amp::CapabilityPayload> on_b; // what B holds of A's offer
  for (int i = 0; i < 300 && !on_b; ++i) {
    clock->Advance(10);
    host.Tick();
    stack_b->Runtime().Drive();
    on_b = stack_b->Runtime().RemoteCapability(peer_a);
  }
  ASSERT_TRUE(connected);
  ASSERT_TRUE(on_b.has_value());
  EXPECT_EQ(on_b->local_peer_id, peer_a);
  EXPECT_TRUE(on_b->listen_multiaddrs.empty()) << "a stranger learned our addresses over ch0";
  host.Stop();
}

// The app's protocols are advertised beside the mesh's own (MeshHost::AdvertiseProtocols): the mesh
// names none of the app's — a host that registers none (a plain node) advertises only its own.
TEST(MeshHostAmpTest, Ch0CapabilityAdvertisesTheAppsProtocolsBesideTheMeshs) {
  ASSERT_GE(sodium_init(), 0);
  auto clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  auto hub = pp::adp::MemoryDatagramIo::MakeHub();
  const auto addr_a = pp::adp::IpEndpoint::V4(10, 0, 4, 1, 1000);
  const auto addr_b = pp::adp::IpEndpoint::V4(10, 0, 4, 2, 2000);
  std::string peer_a;
  std::string peer_b;
  auto stack_a = MakeTestAmpStack(clock, std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_a), &peer_a);
  auto stack_b = MakeTestAmpStack(clock, std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_b), &peer_b);
  ASSERT_TRUE(stack_a && stack_b);
  stack_b->Runtime().SetAcceptInbound(true);
  stack_b->Start();
  auto ma_a = pp::amp::FormatAdpMultiaddr(addr_a, peer_a);
  auto ma_b = pp::amp::FormatAdpMultiaddr(addr_b, peer_b);
  ASSERT_TRUE(ma_a && ma_b);

  const std::string app_protocol = "/test-app/rpc/1.0.0";
  MeshHost host{MeshExecutors{}, MetricsRegistry::Global()}; // manual drive: L4 work inline
  MeshRegistration app = host.AdvertiseProtocols({app_protocol});
  ASSERT_TRUE(static_cast<bool>(MeshHostInternal::AttachAmpStack(host, std::move(stack_a), *ma_a)));
  auto& links = MeshHostInternal::Amp(host)->Runtime();
  ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint("b", *ma_b)));
  links.EnsureAssociation("b", [](pp::amp::LinkRoe) {});
  std::optional<pp::amp::CapabilityPayload> on_b; // what B holds of A's offer
  for (int i = 0; i < 300 && !on_b; ++i) {
    clock->Advance(10);
    host.Tick();
    stack_b->Runtime().Drive();
    on_b = stack_b->Runtime().RemoteCapability(peer_a);
  }
  ASSERT_TRUE(on_b.has_value());
  const std::vector<std::string>& protocols = on_b->protocols;
  const auto has = [&protocols](const std::string& id) {
    return std::find(protocols.begin(), protocols.end(), id) != protocols.end();
  };
  EXPECT_TRUE(has(app_protocol)) << "the app's protocol";
  EXPECT_TRUE(has(kAmpPunchProtocolId)) << "and the mesh's own";
  EXPECT_FALSE(has(kDialBackProtocolId)) << "a device answers no dial-back probes (MB006)";
  EXPECT_FALSE(has("/pp/realtime/1.0.0")) << "the mesh names none of the app's protocols itself";
  host.Stop();
}

// A Blocked peer's link does not stay up — dropped as soon as it connects.
TEST(MeshHostAmpTest, ABlockedPeersLinkIsDroppedOnConnect) {
  ASSERT_GE(sodium_init(), 0);
  auto clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  auto hub = pp::adp::MemoryDatagramIo::MakeHub();
  const auto addr_a = pp::adp::IpEndpoint::V4(10, 0, 3, 1, 1000);
  const auto addr_b = pp::adp::IpEndpoint::V4(10, 0, 3, 2, 2000);
  std::string peer_a;
  std::string peer_b;
  auto stack_a = MakeTestAmpStack(clock, std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_a), &peer_a);
  auto stack_b = MakeTestAmpStack(clock, std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_b), &peer_b);
  ASSERT_TRUE(stack_a && stack_b);
  stack_b->Runtime().SetAcceptInbound(true);
  stack_b->Start();
  auto ma_a = pp::amp::FormatAdpMultiaddr(addr_a, peer_a);
  auto ma_b = pp::amp::FormatAdpMultiaddr(addr_b, peer_b);
  ASSERT_TRUE(ma_a && ma_b);

  AddressDisclosureGate gate;
  AddressDisclosurePolicy policy;
  policy.audience = DirectAudience::Everyone;
  policy.blocked.insert(peer_b);
  gate.Publish(policy);
  MeshHost host{MeshExecutors{}, MetricsRegistry::Global()}; // manual drive: L4 work inline
  host.SetAddressDisclosure(&gate);
  ASSERT_TRUE(static_cast<bool>(MeshHostInternal::AttachAmpStack(host, std::move(stack_a), *ma_a)));
  auto& links = MeshHostInternal::Amp(host)->Runtime();
  std::vector<pp::amp::LinkEvent> events;
  links.AddLinkEventListener([&events](const pp::amp::LinkEvent& event) { events.push_back(event); });
  ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint("b", *ma_b)));
  bool connected = false;
  links.EnsureAssociation("b", [&](pp::amp::LinkRoe r) { connected = static_cast<bool>(r); });
  for (int i = 0; i < 300; ++i) {
    clock->Advance(10);
    host.Tick();
    stack_b->Runtime().Drive();
  }
  ASSERT_TRUE(connected) << "the handshake still completes (the peer is identified by it)";
  EXPECT_FALSE(links.SnapshotByPeerId(peer_b).handle.valid()) << "the Blocked peer's link stayed up";
  bool requested = false;
  for (const auto& event : events) {
    requested |= event.kind == pp::amp::LinkEvent::Kind::Dropped && event.reason == pp::amp::LinkDropReason::Requested;
  }
  EXPECT_TRUE(requested);
  host.Stop();
}

// Going offline probes nothing: links ride out a short outage (a later online change probes them).
TEST(MeshHostAmpTest, GoingOfflineLeavesLinksAlone) {
  ASSERT_GE(sodium_init(), 0);
  SilentPeerFixture f;
  f.SetUp();
  if (::testing::Test::HasFatalFailure()) {
    return;
  }
  f.host.OnLocalNetworkChanged(LocalNetworkChange{true, false, true});
  f.Run(30, 100);
  EXPECT_FALSE(f.Dropped(pp::amp::LinkDropReason::NetworkChanged));
  EXPECT_TRUE(MeshHostInternal::Amp(f.host)->Runtime().SnapshotByDialKey("b").handle.valid());
  f.host.Stop();
}

TEST(LocalNetworkReactionTest, OnlyAMoveOnlineProbes) {
  // {was_online, online, attachment_changed}
  EXPECT_TRUE(DecideLocalNetworkReaction({true, true, true}).probe_links) << "new attachment";
  EXPECT_TRUE(DecideLocalNetworkReaction({false, true, false}).probe_links) << "back online";
  EXPECT_TRUE(DecideLocalNetworkReaction({false, true, false}).reprobe_reachability);
  EXPECT_FALSE(DecideLocalNetworkReaction({true, false, true}).probe_links) << "offline: nothing to probe through";
  EXPECT_FALSE(DecideLocalNetworkReaction({true, true, false}).probe_links) << "cost / label only";
  EXPECT_FALSE(DecideLocalNetworkReaction({true, true, false}).reprobe_reachability);
}

} // namespace
} // namespace pp::mesh
