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
#include "mesh/reach/CircuitRendezvousCoordinator.h"
#include "mesh/host/MeshHost.h"
#include "mesh/reachability/NetIfSnapshot.h"
#include "common/metrics/MetricsRegistry.h"
#include "mesh/connectivity/MeshMediaRelay.h"
#include "crypto/PeerId.h"
#include "amp/testing/WireTesting.h"

#include <gtest/gtest.h>
#include <optional>

#include <algorithm>
#include <atomic>
#include <map>
#include <chrono>
#include <functional>
#include <thread>
#include <mutex>
#include <sodium.h>
namespace pp::mesh {
namespace {

std::unique_ptr<pp::amp::AmpStack> MakeTestAmpStack(const std::shared_ptr<pp::adp::Clock>& clock,
                                                    const std::shared_ptr<pp::adp::DatagramIo>& io,
                                                    std::string* peer_id_out,
                                                    const std::function<void(pp::amp::PeerLinkConfig&)>& tune = {}) {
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
  if (tune) {
    tune(cfg.link_config);
  }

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

TEST(MeshHostAmpTest, AMediaRelayServerAHostMakesTakesNoWorkUntilItsHostSaysSo) {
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
  MetricsRegistry metrics;
  MeshHost host{MeshExecutors{}, metrics}; // manual drive: L4 work inline
  ASSERT_TRUE(static_cast<bool>(MeshHostInternal::AttachAmpStack(host, std::move(stack), *ma)));

  {
    // As made, before any hosting starts it: no work taken until the host says so.
    auto made = MeshHostInternal::NewMediaRelayServer(MeshHostInternal::Amp(host)->Runtime(), metrics);
    ASSERT_NE(made, nullptr);
    EXPECT_FALSE(made->IsStarted());
    EXPECT_FALSE(made->ServeInbound());
  }
  // The host's own, started on every host: serving only as its host chose.
  MediaRelayServer* server = MeshHostInternal::AmpMediaRelayServer(host);
  ASSERT_NE(server, nullptr);
  EXPECT_TRUE(server->IsStarted());
  EXPECT_FALSE(server->ServeInbound());
  EXPECT_FALSE(host.Serving().media_relay);
  ASSERT_TRUE(host.SetMediaRelayServeInbound(true));
  EXPECT_TRUE(host.Serving().media_relay);

  host.Stop();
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
  std::unique_ptr<pp::amp::AmpStack> stack_c;
  MetricsRegistry metrics;                 // this host's own: only its link shows
  MeshHost host{MeshExecutors{}, metrics}; // manual drive: L4 work inline
  std::vector<pp::amp::LinkEvent> events;
  /** Runs once the host has its Amp stack, before the link to B comes up. */
  std::function<void()> after_attach;
  /**
   * B, and a peer C that keeps answering, sit outside the host's own networks (documentation ranges; the host on
   * 10.0.1.0/24): what the host hears from C counts as heard from outside. Otherwise all three share 10.0.1.0/24.
   */
  bool outside = false;
  std::string peer_b;
  std::string peer_c;
  std::string multiaddr_b;

  void SetUp() {
    // The host's interfaces as the snapshot lists them: the one network it is on.
    reachability_netif::NetIfSnapshot::ResetForTest([] {
      reachability_netif::NetIfLists lists;
      lists.attached_networks = {"10.0.1.0/24"};
      return lists;
    });
    const auto addr_a = pp::adp::IpEndpoint::V4(10, 0, 1, 1, 1000);
    const auto addr_b =
        outside ? pp::adp::IpEndpoint::V4(203, 0, 113, 2, 2000) : pp::adp::IpEndpoint::V4(10, 0, 1, 2, 2000);
    const auto addr_c =
        outside ? pp::adp::IpEndpoint::V4(198, 51, 100, 3, 3000) : pp::adp::IpEndpoint::V4(10, 0, 1, 3, 3000);
    io_b = std::make_shared<pp::adp::LossyDatagramIo>(std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_b));
    std::string peer_a;
    auto stack_a = MakeTestAmpStack(clock, std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_a), &peer_a);
    stack_b = MakeTestAmpStack(clock, io_b, &peer_b);
    stack_c = MakeTestAmpStack(clock, std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_c), &peer_c);
    ASSERT_TRUE(stack_a && stack_b && stack_c);
    stack_b->Runtime().SetAcceptInbound(true);
    stack_b->Start();
    stack_c->Runtime().SetAcceptInbound(true);
    stack_c->Start();
    auto ma_a = pp::amp::FormatAdpMultiaddr(addr_a, peer_a);
    auto ma_b = pp::amp::FormatAdpMultiaddr(addr_b, peer_b);
    auto ma_c = pp::amp::FormatAdpMultiaddr(addr_c, peer_c);
    ASSERT_TRUE(ma_a && ma_b && ma_c);
    multiaddr_b = *ma_b;
    ASSERT_TRUE(static_cast<bool>(MeshHostInternal::AttachAmpStack(host, std::move(stack_a), *ma_a)));
    if (after_attach) {
      after_attach();
    }
    auto& links = MeshHostInternal::Amp(host)->Runtime();
    links.AddLinkEventListener([this](const pp::amp::LinkEvent& event) { events.push_back(event); });
    ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint("b", *ma_b)));
    ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint("c", *ma_c)));
    bool connected = false;
    bool connected_c = false;
    links.EnsureAssociation("b", [&](pp::amp::LinkRoe r) { connected = static_cast<bool>(r); });
    links.EnsureAssociation("c", [&](pp::amp::LinkRoe r) { connected_c = static_cast<bool>(r); });
    Run(200, 10);
    ASSERT_TRUE(connected && connected_c);
    links.MarkHot("b"); // hot: its liveness window is far longer than the test
    links.MarkHot("c");
    Run(10, 100);
    io_b->SetDropRate(1.0);
  }

  ~SilentPeerFixture() { reachability_netif::NetIfSnapshot::ResetForTest(); }

  void Run(const int rounds, const int64_t step_ms) {
    for (int i = 0; i < rounds; ++i) {
      clock->Advance(step_ms);
      host.Tick();
      stack_b->Runtime().Drive();
      stack_c->Runtime().Drive();
    }
  }

  /** C answers a probe: the host hears from it now. */
  void HearFromC() {
    auto chat = MeshHostInternal::ChatDeps(host);
    ASSERT_TRUE(chat.has_value());
    std::optional<bool> alive;
    chat->links.VerifyLink(peer_c, std::chrono::milliseconds(0), [&](bool ok) { alive = ok; });
    for (int i = 0; i < 20 && !alive; ++i) {
      Run(1, 10);
    }
    ASSERT_TRUE(alive.value_or(false)) << "C answers";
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
// Down (keepalive lost) when a kept-alive link goes silent while the host hears another peer outside its own
// network, Unknown again on another network. The host gave Amp its network from the interface listing.
TEST(MeshHostAmpTest, TheReachRecordFollowsAPeerUpAndGone) {
  ASSERT_GE(sodium_init(), 0);
  SilentPeerFixture f;
  f.outside = true;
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
  const MeshAttachedNetworks attached = f.host.AttachedNetworks();
  EXPECT_EQ(attached.networks, std::vector<std::string>{"10.0.1.0/24"});
  EXPECT_EQ(attached.sets_applied, 1u);
  EXPECT_EQ(attached.sets_refused, 0u);
  const PeerReachRecord& record = connectivity.ReachRecord();
  EXPECT_EQ(record.Facts(f.peer_b, connectivity.NetworkGeneration()).state, PeerReachState::Live);
  EXPECT_EQ(record.Facts(f.peer_b, connectivity.NetworkGeneration()).last_ok_path, PeerLinkKind::Direct);

  // B went silent in SetUp; C, outside the host's network, is heard after that. The hot link's liveness window
  // runs out.
  f.HearFromC();
  for (int i = 0; i < 1200 && !f.Dropped(pp::amp::LinkDropReason::ConnectionDead); ++i) {
    f.Run(1, 100);
  }
  ASSERT_TRUE(f.Dropped(pp::amp::LinkDropReason::ConnectionDead));
  f.Run(5, 10);
  const PeerReachFacts gone = record.Facts(f.peer_b, connectivity.NetworkGeneration());
  EXPECT_EQ(gone.state, PeerReachState::Down);
  EXPECT_EQ(gone.last_failure, PeerReachFailure::KeepaliveLost);
  EXPECT_EQ(gone.failed_at, std::vector<std::string>{f.multiaddr_b}) << "the address this host dialled it at";
  EXPECT_EQ(record.Stats().failures_taken, 1u);
  EXPECT_FALSE(record.MayDial(f.peer_b, PeerReachRecord::NowMs(), connectivity.NetworkGeneration()));

  f.host.OnLocalNetworkChanged(LocalNetworkChange{true, true, true});
  EXPECT_EQ(record.Facts(f.peer_b, connectivity.NetworkGeneration()).state, PeerReachState::Unknown)
      << "judged on the old network";
  connectivity.Clear();
  f.host.Stop();
}

// An answer from a proved address (an admission refusal, a full table, another identity, another version) ends the dial
// in one round trip, so on a quiet host nobody outside is heard in that time. Amp names it (LinkEvent::proved_answer):
// the network worked, and the record takes it at that address (docs/PEER_REACH.md § 4.2a). Silence from a proved
// address on the same quiet host is not taken; nor is an unproven address's answer before it. A proved answer before a
// silent unproven address is.
TEST(MeshHostAmpTest, AnAnswerFromAProvedAddressIsTakenOnAQuietHost) {
  ASSERT_GE(sodium_init(), 0);
  SilentPeerFixture f;
  f.outside = true;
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
  // Quiet: nothing heard from outside for a while (C's link is up and still).
  f.Run(30, 100);

  std::string peer_admission;
  std::string peer_full;
  auto stack_admission = MakeTestAmpStack(
      f.clock, std::make_shared<pp::adp::MemoryDatagramIo>(f.hub, pp::adp::IpEndpoint::V4(198, 51, 100, 4, 4000)),
      &peer_admission);
  auto stack_full = MakeTestAmpStack(
      f.clock, std::make_shared<pp::adp::MemoryDatagramIo>(f.hub, pp::adp::IpEndpoint::V4(198, 51, 100, 5, 5000)),
      &peer_full, [](pp::amp::PeerLinkConfig& config) { config.max_links = 0; });
  ASSERT_TRUE(stack_admission && stack_full);
  stack_admission->Runtime().SetAcceptInbound(true);
  stack_admission->Runtime().SetInboundAdmission([] { return false; });
  stack_admission->Start();
  stack_full->Runtime().SetAcceptInbound(true);
  stack_full->Start();
  const auto addr_old = pp::adp::IpEndpoint::V4(198, 51, 100, 6, 6000);
  pp::adp::MemoryDatagramIo old_node(f.hub, addr_old);
  const std::vector<uint8_t> kOtherVersion = {3};
  auto other_keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(other_keys);
  const std::string peer_other = *crypto::PeerIdFromMlDsaPublicKey(other_keys->public_key);
  auto old_keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(old_keys);
  const std::string peer_old = *crypto::PeerIdFromMlDsaPublicKey(old_keys->public_key);

  auto silent_keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(silent_keys);
  const std::string peer_silent = *crypto::PeerIdFromMlDsaPublicKey(silent_keys->public_key);

  auto mixed_keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(mixed_keys);
  const std::string peer_mixed = *crypto::PeerIdFromMlDsaPublicKey(mixed_keys->public_key);
  auto refused_keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(refused_keys);
  const std::string peer_refused = *crypto::PeerIdFromMlDsaPublicKey(refused_keys->public_key);
  const auto nobody_at = [](uint8_t host) { return pp::adp::IpEndpoint::V4(198, 51, 100, host, 7000); };

  using Kind = pp::amp::DialAnswerKind;
  struct Case {
    std::string name;
    std::string peer;
    pp::adp::IpEndpoint at;                    // proved: the host's own word
    std::optional<pp::adp::IpEndpoint> before; // unproven, registered after it: tried before it
    std::optional<pp::adp::IpEndpoint> after;  // unproven, registered before it: tried after it
    std::optional<Kind> answer;
    PeerReachState state;
    PeerReachFailure failure;
  };
  const std::vector<Case> cases = {
      {"admission",
       peer_admission,
       pp::adp::IpEndpoint::V4(198, 51, 100, 4, 4000),
       {},
       {},
       Kind::Close,
       PeerReachState::Down,
       PeerReachFailure::Refused},
      {"table-full",
       peer_full,
       pp::adp::IpEndpoint::V4(198, 51, 100, 5, 5000),
       {},
       {},
       Kind::Close,
       PeerReachState::Down,
       PeerReachFailure::Refused},
      {"another-identity",
       peer_other,
       pp::adp::IpEndpoint::V4(198, 51, 100, 3, 3000),
       {},
       {},
       Kind::OtherIdentity,
       PeerReachState::Down,
       PeerReachFailure::Refused}, // C answers there
      {"another-version",
       peer_old,
       addr_old,
       {},
       {},
       Kind::VersionReply,
       PeerReachState::Down,
       PeerReachFailure::VersionMismatch},
      {"silence", peer_silent, nobody_at(7), {}, {}, {}, PeerReachState::Unknown, PeerReachFailure::None},
      // Another version at an unproven address, then silence at the proved one: no proved answer, silence.
      {"unproven-answer-then-silence",
       peer_mixed,
       nobody_at(8),
       addr_old,
       {},
       {},
       PeerReachState::Unknown,
       PeerReachFailure::None},
      // A refusal at the proved address (the admission stack refuses every PeerId), then silence at an unproven one.
      {"answer-then-unproven-silence",
       peer_refused,
       pp::adp::IpEndpoint::V4(198, 51, 100, 4, 4000),
       {},
       nobody_at(9),
       Kind::Close,
       PeerReachState::Down,
       PeerReachFailure::Refused},
  };
  auto& links = MeshHostInternal::Amp(f.host)->Runtime();
  const PeerReachRecord& record = connectivity.ReachRecord();
  for (const Case& c : cases) {
    const auto ma = pp::amp::FormatAdpMultiaddr(c.at, c.peer);
    ASSERT_TRUE(ma);
    if (c.after) {
      const auto named = pp::amp::FormatAdpMultiaddr(*c.after, c.peer);
      ASSERT_TRUE(named);
      ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint(c.peer, *named, pp::amp::AddressProof::Unproven)));
    }
    ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint(c.peer, *ma))) << "proved: the host's own word";
    if (c.before) {
      const auto named = pp::amp::FormatAdpMultiaddr(*c.before, c.peer);
      ASSERT_TRUE(named);
      ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint(c.peer, *named, pp::amp::AddressProof::Unproven)));
    }
    std::optional<bool> ok;
    const size_t seen = f.events.size();
    size_t old_answered = 0;
    links.EnsureAssociation(c.peer, [&](pp::amp::LinkRoe r) { ok = static_cast<bool>(r); });
    for (int i = 0; i < 1500 && !ok; ++i) {
      while (auto got = old_node.RecvFrom()) {
        if (!got->has_value()) {
          break;
        }
        (void)old_node.SendTo((*got)->first, pp::amp::testing::EncodeVersionNegotiation((*got)->second, kOtherVersion));
        ++old_answered;
      }
      f.Run(1, 10);
      stack_admission->Runtime().Drive();
      stack_full->Runtime().Drive();
    }
    f.Run(3, 10);
    ASSERT_TRUE(ok.has_value()) << c.name;
    EXPECT_FALSE(*ok) << c.name;
    EXPECT_EQ(old_answered > 0, c.at == addr_old || c.before == addr_old) << c.name << ": the old node answered";
    bool failed_event = false;
    for (size_t i = seen; i < f.events.size(); ++i) {
      const pp::amp::LinkEvent& e = f.events[i];
      if (e.kind == pp::amp::LinkEvent::Kind::DialFailed) {
        failed_event = true;
        EXPECT_FALSE(e.heard_outside) << c.name << ": quiet, nobody outside heard during the dial";
        EXPECT_EQ(e.proved_addresses_tried, std::vector<std::string>{*ma}) << c.name;
        EXPECT_EQ(e.proved_answer.has_value(), c.answer.has_value()) << c.name;
        if (e.proved_answer && c.answer) {
          EXPECT_EQ(e.proved_answer->kind, *c.answer) << c.name;
          EXPECT_EQ(e.proved_answer->address, *ma) << c.name;
        }
      }
    }
    EXPECT_TRUE(failed_event) << c.name;
    const PeerReachFacts facts = record.Facts(c.peer, connectivity.NetworkGeneration());
    EXPECT_EQ(facts.state, c.state) << c.name;
    EXPECT_EQ(facts.last_failure, c.failure) << c.name;
    if (c.state == PeerReachState::Down) {
      EXPECT_EQ(facts.failed_at, std::vector<std::string>{*ma}) << c.name;
    }
  }
  const PeerReachRecordStats stats = record.Stats();
  // Failures taken: the five answers, and B's link when its liveness window ran out meanwhile (silent since SetUp).
  EXPECT_EQ(stats.failures_taken_answers, 5u);
  EXPECT_LE(stats.failures_taken - stats.failures_taken_answers, 1u);
  EXPECT_EQ(stats.failures_not_taken_nobody_heard, 2u) << "the silences";
  EXPECT_EQ(stats.failures_not_taken_unproven, 0u);
  connectivity.Clear();
  f.host.Stop();
}

// A peer that answers from another address than the one dialed (a multi-homed host, a hairpinning router): the dial
// completes at the dialed address (Connected names it), and the path moves to the answering one at its first
// authenticated packet (PathChanged, after Connected). The record has the peer Live with no failure; a path change
// says nothing of reach. The completed dial proves the address dialed, not the answering one: a later dial that fails
// tried the dialed address as proved.
TEST(MeshHostAmpTest, APeerAnsweringFromAnotherAddressIsLiveAndTheDialedAddressProved) {
  ASSERT_GE(sodium_init(), 0);
  SilentPeerFixture f;
  f.outside = true;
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
  const PeerReachRecordStats before = connectivity.ReachRecord().Stats();

  // D answers from `answering`; what is sent to `dialed` reaches D's socket with its sender kept.
  const auto dialed = pp::adp::IpEndpoint::V4(198, 51, 100, 10, 1000);
  const auto answering = pp::adp::IpEndpoint::V4(198, 51, 100, 11, 1100);
  std::string peer_d;
  auto stack_d = MakeTestAmpStack(f.clock, std::make_shared<pp::adp::MemoryDatagramIo>(f.hub, answering), &peer_d);
  ASSERT_TRUE(stack_d);
  stack_d->Runtime().SetAcceptInbound(true);
  stack_d->Start();
  pp::adp::MemoryDatagramIo front(f.hub, dialed);
  bool d_answers = true;
  const auto run = [&](const int rounds) {
    for (int i = 0; i < rounds; ++i) {
      f.Run(1, 10);
      for (auto got = front.RecvFrom(); got && got->has_value(); got = front.RecvFrom()) {
        if (d_answers) {
          ASSERT_TRUE(static_cast<bool>(f.hub->Deliver((*got)->first, answering, std::move((*got)->second))));
        }
      }
      if (d_answers) {
        stack_d->Runtime().Drive();
      }
    }
  };
  const auto ma_dialed = pp::amp::FormatAdpMultiaddr(dialed, peer_d);
  const auto ma_answering = pp::amp::FormatAdpMultiaddr(answering, peer_d);
  ASSERT_TRUE(ma_dialed && ma_answering);
  auto& links = MeshHostInternal::Amp(f.host)->Runtime();
  // Unproven: only the completed dial can prove it.
  ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint(peer_d, *ma_dialed, pp::amp::AddressProof::Unproven)));
  const size_t seen = f.events.size();
  std::optional<bool> ok;
  links.EnsureAssociation(peer_d, [&](pp::amp::LinkRoe r) { ok = static_cast<bool>(r); });
  const auto path_changed = [&] {
    for (size_t i = seen; i < f.events.size(); ++i) {
      if (f.events[i].kind == pp::amp::LinkEvent::Kind::PathChanged && f.events[i].peer_id == peer_d) {
        return i;
      }
    }
    return f.events.size();
  };
  for (int i = 0; i < 1000 && (!ok || path_changed() == f.events.size()); ++i) {
    run(1);
  }
  ASSERT_TRUE(ok.value_or(false)) << "the dial completes though every answer comes from another address";
  const size_t moved = path_changed();
  ASSERT_LT(moved, f.events.size()) << "the path moves to the answering address";
  size_t connected = f.events.size();
  for (size_t i = seen; i < f.events.size(); ++i) {
    const pp::amp::LinkEvent& e = f.events[i];
    if (e.peer_id != peer_d) {
      continue;
    }
    EXPECT_NE(e.kind, pp::amp::LinkEvent::Kind::DialFailed);
    EXPECT_NE(e.kind, pp::amp::LinkEvent::Kind::Dropped);
    if (e.kind == pp::amp::LinkEvent::Kind::Connected && connected == f.events.size()) {
      connected = i;
      EXPECT_TRUE(e.outbound);
      ASSERT_TRUE(e.remote.has_value());
      EXPECT_EQ(*e.remote, dialed) << "Connected names the address dialed";
    }
  }
  ASSERT_LT(connected, moved) << "PathChanged follows Connected";
  ASSERT_TRUE(f.events[moved].previous_remote.has_value() && f.events[moved].remote.has_value());
  EXPECT_EQ(*f.events[moved].previous_remote, dialed);
  EXPECT_EQ(*f.events[moved].remote, answering);
  run(5); // link events are posted

  const PeerReachRecord& record = connectivity.ReachRecord();
  const PeerReachFacts live = record.Facts(peer_d, connectivity.NetworkGeneration());
  EXPECT_EQ(live.state, PeerReachState::Live);
  EXPECT_EQ(live.last_ok_path, PeerLinkKind::Direct);
  EXPECT_EQ(live.last_failure, PeerReachFailure::None);
  EXPECT_EQ(live.fails_in_row, 0);
  EXPECT_TRUE(live.failed_at.empty());
  const PeerReachRecordStats after_path = record.Stats();
  EXPECT_EQ(after_path.failures_taken, before.failures_taken);
  EXPECT_EQ(after_path.failures_not_taken_unproven, before.failures_not_taken_unproven);
  EXPECT_EQ(after_path.failures_not_taken_nobody_heard, before.failures_not_taken_nobody_heard);
  EXPECT_EQ(after_path.failures_not_taken_carried, before.failures_not_taken_carried);

  // The link goes (this host's own drop), D falls silent, and the host dials again: the dial tries the address it
  // dialed before, proved by that dial; the answering address was never a candidate.
  EXPECT_GT(links.RequestDropLink(peer_d), 0u);
  run(20);
  d_answers = false;
  const size_t seen_again = f.events.size();
  std::optional<bool> again;
  links.EnsureAssociation(peer_d, [&](pp::amp::LinkRoe r) { again = static_cast<bool>(r); });
  for (int i = 0; i < 1500 && !again; ++i) {
    run(1);
  }
  ASSERT_TRUE(again.has_value());
  EXPECT_FALSE(*again);
  bool failed_event = false;
  for (size_t i = seen_again; i < f.events.size(); ++i) {
    const pp::amp::LinkEvent& e = f.events[i];
    if (e.kind == pp::amp::LinkEvent::Kind::DialFailed && e.peer_id == peer_d) {
      failed_event = true;
      EXPECT_EQ(e.proved_addresses_tried, std::vector<std::string>{*ma_dialed});
      EXPECT_FALSE(e.proved_answer.has_value()) << "silence";
    }
  }
  EXPECT_TRUE(failed_event);
  connectivity.Clear();
  f.host.Stop();
}

// A hop with no address of its own but one booked behind (an appended address, v16.37): the walk for a bridge puts
// back only what the book held as the hop's own, so the booked one is not made the hop's own.
TEST(MeshHostAmpTest, TheRendezvousSurfacePutsBackNoAddressBookedBehind) {
  ASSERT_GE(sodium_init(), 0);
  SilentPeerFixture f;
  f.SetUp();
  if (::testing::Test::HasFatalFailure()) {
    return;
  }
  auto keys = crypto::MlDsa::GenerateKeyPair();
  const std::string hop = *crypto::PeerIdFromMlDsaPublicKey(keys->public_key);
  const std::string booked = *pp::amp::FormatAdpMultiaddr(pp::adp::IpEndpoint::V4(203, 0, 113, 23, 2323), hop);
  auto& links = MeshHostInternal::Amp(f.host)->Runtime();
  ASSERT_TRUE(links.AppendEndpoint(hop, booked).valueOr(false));
  ASSERT_EQ(links.HeldMultiaddr(hop), std::nullopt);

  CircuitRendezvousCoordinator rendezvous;
  CircuitRendezvousDeps deps;
  deps.mesh = [&f]() { return &f.host; };
  deps.rendezvous_candidates = [&hop]() {
    MeshHopCandidate by_book; // no address of its own
    by_book.peer_id = hop;
    by_book.affinity = MeshHopAffinity::DhtDiscovered;
    return std::vector<MeshHopCandidate>{by_book};
  };
  rendezvous.SetDeps(std::move(deps));
  (void)rendezvous.DialableRelayIds("");
  f.Run(2, 10);
  EXPECT_EQ(links.HeldMultiaddr(hop), std::nullopt) << "the booked address is not the hop's own";
  EXPECT_EQ(links.PreferredMultiaddr(hop), booked) << "a dial still tries it";
  rendezvous.Clear();
  f.host.Stop();
}

// The rendezvous surface's hops, walked for a bridge (DialableRelayIds): a hop the DHT found is registered unproved,
// and so is a hop's address the dial book held, put back. A hop the app named (a contact) is its word: proved
// (docs/PEER_REACH.md § 4.2a). Each is dialled where nobody answers; the failed dial says what it tried as proved.
TEST(MeshHostAmpTest, TheRendezvousSurfaceProvesOnlyTheAppsHops) {
  ASSERT_GE(sodium_init(), 0);
  SilentPeerFixture f;
  f.SetUp();
  if (::testing::Test::HasFatalFailure()) {
    return;
  }
  const auto peer_at = [](const uint8_t last, const uint16_t port, std::string* multiaddr) {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    const std::string peer = *crypto::PeerIdFromMlDsaPublicKey(keys->public_key);
    // Public (the surface registers no private hop address), and nobody there.
    *multiaddr = *pp::amp::FormatAdpMultiaddr(pp::adp::IpEndpoint::V4(203, 0, 113, last, port), peer);
    return peer;
  };
  std::string found_ma;
  std::string dht_ma;
  std::string contact_ma;
  const std::string found = peer_at(20, 2020, &found_ma);
  const std::string dht = peer_at(21, 2121, &dht_ma);
  const std::string contact = peer_at(22, 2222, &contact_ma);
  auto& links = MeshHostInternal::Amp(f.host)->Runtime();
  // As a found record's address is registered (MeshConnectivity, unproved): the hop's Preferred.
  ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint(found, found_ma, pp::amp::AddressProof::Unproven)));

  CircuitRendezvousCoordinator rendezvous;
  CircuitRendezvousDeps deps;
  deps.mesh = [&f]() { return &f.host; };
  deps.rendezvous_candidates = [&]() {
    MeshHopCandidate by_book; // no address of its own: the book's Preferred is put back
    by_book.peer_id = found;
    by_book.affinity = MeshHopAffinity::DhtDiscovered;
    MeshHopCandidate by_dht;
    by_dht.peer_id = dht;
    by_dht.multiaddr = dht_ma;
    by_dht.affinity = MeshHopAffinity::DhtDiscovered;
    MeshHopCandidate by_app;
    by_app.peer_id = contact;
    by_app.multiaddr = contact_ma;
    by_app.affinity = MeshHopAffinity::Contact;
    return std::vector<MeshHopCandidate>{by_book, by_dht, by_app};
  };
  rendezvous.SetDeps(std::move(deps));
  (void)rendezvous.DialableRelayIds("");
  f.Run(2, 10);

  std::map<std::string, std::vector<std::string>> tried;
  links.AddLinkEventListener([&](const pp::amp::LinkEvent& event) {
    if (event.kind == pp::amp::LinkEvent::Kind::DialFailed) {
      tried[event.peer_id] = event.proved_addresses_tried;
    }
  });
  for (const std::string& peer : {found, dht, contact}) {
    links.EnsureAssociation(peer, [](pp::amp::LinkRoe) {});
  }
  for (int i = 0; i < 300 && tried.size() < 3; ++i) {
    f.Run(1, 100);
  }
  ASSERT_EQ(tried.size(), 3u) << "each dial failed";
  EXPECT_TRUE(tried[found].empty()) << "put back: still unproved";
  EXPECT_TRUE(tried[dht].empty()) << "the DHT's word";
  EXPECT_EQ(tried[contact], std::vector<std::string>{contact_ma}) << "the app's word";
  rendezvous.Clear();
  f.host.Stop();
}

// A link lost while the host heard nobody outside its own network (every peer on it) says nothing of the peer: this
// host's own way out may be what failed. The record keeps what it had, and counts why (docs/PEER_REACH.md § 4.2a).
TEST(MeshHostAmpTest, ALinkLostWhileNobodyOutsideWasHeardMarksNothing) {
  ASSERT_GE(sodium_init(), 0);
  SilentPeerFixture f; // B and C on the host's own network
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
  f.HearFromC();
  for (int i = 0; i < 1200 && !f.Dropped(pp::amp::LinkDropReason::ConnectionDead); ++i) {
    f.Run(1, 100);
  }
  ASSERT_TRUE(f.Dropped(pp::amp::LinkDropReason::ConnectionDead));
  f.Run(5, 10);
  const PeerReachRecord& record = connectivity.ReachRecord();
  EXPECT_EQ(record.Facts(f.peer_b, connectivity.NetworkGeneration()).state, PeerReachState::Live) << "not taken";
  EXPECT_EQ(record.Stats().failures_taken, 0u);
  EXPECT_EQ(record.Stats().failures_not_taken_nobody_heard, 1u);
  connectivity.Clear();
  f.host.Stop();
}

// docs/PEER_REACH.md § 8: a link that still reads Connected to a peer that is gone, asked to prove it
// is alive, is evicted within the grace — and the record holds the peer down before the caller hears (the host heard
// another peer outside its own network meanwhile).
TEST(MeshHostAmpTest, VerifyingASilentLinkMarksThePeerDownFirst) {
  ASSERT_GE(sodium_init(), 0);
  SilentPeerFixture f;
  f.outside = true;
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
  f.HearFromC();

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

// A started host gives Amp the networks its interfaces are on: at Start, then after each listing that changed them.
// A list Amp refuses leaves the one it holds; a list past Amp's 64 is cut to 64.
TEST(MeshHostAmpTest, TheHostGivesAmpItsNetworksAtStartAndOnEachChange) {
  std::mutex mu;
  std::vector<std::string> listed = {"10.0.1.0/24"};
  reachability_netif::NetIfSnapshot::ResetForTest([&] {
    reachability_netif::NetIfLists lists;
    std::lock_guard lock(mu);
    lists.attached_networks = listed;
    return lists;
  });
  const auto list = [&](std::vector<std::string> networks) {
    {
      std::lock_guard lock(mu);
      listed = std::move(networks);
    }
    reachability_netif::NetIfSnapshot::RefreshSoon();
  };
  const auto wait_for = [](const std::function<bool()>& done) {
    for (int i = 0; i < 300 && !done(); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return done();
  };
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(keys);
  MetricsRegistry metrics;
  MeshHost host{MeshExecutors{}, metrics};
  MeshHostConfig config;
  config.mesh_enabled = true;
  config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
  config.host.device_ml_dsa_public_key = std::move(keys->public_key);
  ASSERT_TRUE(host.Start(config).isOk());
  MeshAttachedNetworks attached = host.AttachedNetworks();
  EXPECT_EQ(attached.networks, std::vector<std::string>{"10.0.1.0/24"}) << "at Start";
  EXPECT_EQ(attached.sets_applied, 1u);

  const std::vector<std::string> moved = {"10.0.2.0/24", "2001:db8::/64"};
  list(moved);
  EXPECT_TRUE(wait_for([&] { return host.AttachedNetworks().networks == moved; })) << "on the change";
  EXPECT_EQ(host.AttachedNetworks().sets_applied, 2u);

  list({"10.0.3.0/24", "not a network"});
  EXPECT_TRUE(wait_for([&] { return host.AttachedNetworks().sets_refused == 1; }));
  attached = host.AttachedNetworks();
  EXPECT_EQ(attached.networks, moved) << "refused: the list held stays";
  EXPECT_EQ(attached.sets_applied, 2u);

  std::vector<std::string> many;
  for (int i = 0; i < 70; ++i) {
    many.push_back("10." + std::to_string(i) + ".0.0/16");
  }
  list(many);
  EXPECT_TRUE(wait_for([&] { return host.AttachedNetworks().sets_applied == 3; }));
  attached = host.AttachedNetworks();
  ASSERT_EQ(attached.networks.size(), 64u) << "Amp's most";
  EXPECT_EQ(attached.networks.back(), "10.63.0.0/16");

  // Stopped, then started again on the same listing: the new Amp is given them too.
  host.Stop();
  EXPECT_TRUE(host.AttachedNetworks().networks.empty()) << "no Amp holds them";
  ASSERT_TRUE(host.Start(config).isOk());
  attached = host.AttachedNetworks();
  EXPECT_EQ(attached.networks.size(), 64u);
  EXPECT_EQ(attached.sets_applied, 4u) << "a new Amp, the same list: given again";

  host.Stop();
  reachability_netif::NetIfSnapshot::ResetForTest();
}

// The interface snapshot is process-wide: a listing that ends tells every registered host, on whichever thread listed.
// Listings end here, on a thread of their own, while hosts start, rebuild their Amp stack and stop. Each host gives
// only the Amp it runs (thread sanitizer: no race), and after the churn a host holds the last listing.
TEST(MeshHostAmpTest, ListingsEndingWhileHostsStartRebuildAndStopAreSafe) {
  ASSERT_GE(sodium_init(), 0);
  std::mutex mu;
  std::vector<std::string> listed = {"10.0.1.0/24"};
  reachability_netif::NetIfSnapshot::ResetForTest([&] {
    reachability_netif::NetIfLists lists;
    std::lock_guard lock(mu);
    lists.attached_networks = listed;
    return lists;
  });
  const auto config_with_keys = [] {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    MeshHostConfig config;
    config.mesh_enabled = true;
    config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
    config.host.device_ml_dsa_public_key = std::move(keys->public_key);
    return config;
  };
  MetricsRegistry metrics_a;
  MetricsRegistry metrics_b;
  MeshHost host_a{MeshExecutors{}, metrics_a};
  MeshHost host_b{MeshExecutors{}, metrics_b};
  const MeshHostConfig config_a = config_with_keys();
  const MeshHostConfig config_b = config_with_keys();
  auto clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  auto hub = pp::adp::MemoryDatagramIo::MakeHub();

  std::atomic<bool> churning{true};
  std::thread lister([&] {
    for (int i = 0; churning.load(); ++i) {
      {
        std::lock_guard lock(mu);
        listed = {"10.0." + std::to_string(i % 7) + ".0/24", "2001:db8::/64"};
      }
      reachability_netif::NetIfSnapshot::RefreshSoon(); // listed on the newest host's worker, else not at all
      reachability_netif::NetIfSnapshot::AgeForTest();
      (void)reachability_netif::NetIfSnapshot::Current(); // stale: listed again, here when no host is registered
    }
  });
  for (int round = 0; round < 20; ++round) {
    ASSERT_TRUE(host_a.Start(config_a).isOk());
    ASSERT_TRUE(host_b.Start(config_b).isOk());
    std::string peer;
    auto stack = MakeTestAmpStack(
        clock, std::make_shared<pp::adp::MemoryDatagramIo>(hub, pp::adp::IpEndpoint::V4(10, 0, 9, 1, 1000)), &peer);
    ASSERT_TRUE(stack);
    const std::string listen = *pp::amp::FormatAdpMultiaddr(pp::adp::IpEndpoint::V4(10, 0, 9, 1, 1000), peer);
    ASSERT_TRUE(static_cast<bool>(MeshHostInternal::AttachAmpStack(host_b, std::move(stack), listen)));
    host_a.Stop();
    host_b.Stop();
  }
  churning.store(false);
  lister.join();

  ASSERT_TRUE(host_a.Start(config_a).isOk());
  const std::vector<std::string> last = {"192.168.7.0/24"};
  {
    std::lock_guard lock(mu);
    listed = last;
  }
  reachability_netif::NetIfSnapshot::RefreshSoon();
  for (int i = 0; i < 300 && host_a.AttachedNetworks().networks != last; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_EQ(host_a.AttachedNetworks().networks, last);
  host_a.Stop();
  reachability_netif::NetIfSnapshot::ResetForTest();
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
