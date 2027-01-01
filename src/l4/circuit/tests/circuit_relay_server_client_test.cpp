#include "mesh/l4/circuit/client/CircuitClientCoordinator.h"
#include "mesh/l4/circuit/serve/CircuitRelayServer.h"
#include "mesh/l4/circuit/CircuitServeDialPolicy.h"

#include "mesh/l4/shared/ProductChannelPolicies.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/L3/ChannelSession.h"
#include "mesh/testing/mesh_triple_harness.h"
#include "mesh/types/RelayScope.h"
#include "mesh/types/ServiceLoad.h"

#include <gtest/gtest.h>
#include <thread>
#include <chrono>

#include <algorithm>
#include <atomic>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

inline constexpr const char* kAmpBridgeTargetProtocol = "/test/circuit-relay-bridge/1.0.0";

class CircuitRelayServerClientTest : public ::testing::Test {
protected:
  void SetUp() override {
    auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
    harness_ = std::move(*created);

    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("relay", harness_->ma_r)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_b->RegisterEndpoint("relay", harness_->ma_r)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint("a", harness_->ma_a)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint("b", harness_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint(harness_->peer_id_b, harness_->ma_b)));

    relay_ = std::make_unique<CircuitRelayServer>(*harness_->runtime_r);
    client_ = std::make_unique<CircuitClientCoordinator>(*harness_->runtime_a);
    client_b_ = std::make_unique<CircuitClientCoordinator>(*harness_->runtime_b);
    relay_->Start();
    client_->Start();
    client_b_->Start();
  }

  void TearDown() override {
    target_session_.reset();
    if (harness_) {
      harness_->runtime_b->RemoveProtocolHandler(kAmpBridgeTargetProtocol);
    }
    if (client_b_) {
      client_b_->Stop();
    }
    if (client_) {
      client_->Stop();
    }
    if (relay_) {
      relay_->Stop();
    }
    client_b_.reset();
    client_.reset();
    relay_.reset();
    harness_.reset();
  }

  void ArmTargetReader() {
    harness_->runtime_b->SetProtocolHandler(kAmpBridgeTargetProtocol, [this](pp::amp::LinkHandle /*handle*/,
                                                                             const std::string& remote_peer_id,
                                                                             const uint32_t channel_id) {
      auto session = harness_->runtime_b->BindChannel(remote_peer_id, channel_id, pp::amp::CircuitTunnelChannelPolicy(),
                                                      [this](Roe<std::vector<uint8_t>> frame) {
                                                        if (!frame) {
                                                          return false;
                                                        }
                                                        std::lock_guard lock(target_mu_);
                                                        target_received_ = *frame;
                                                        target_got_ = true;
                                                        return true;
                                                      });
      target_session_ = session;
    });
  }

  struct BridgeWait {
    std::atomic<bool> done{false};
    CircuitClientCoordinator::BridgeRoe result =
        CircuitClientCoordinator::Failure::Of(CircuitTunnelErr::Generic, "pending");

    CircuitClientCoordinator::BridgeFinished Fn() {
      return [this](CircuitClientCoordinator::BridgeRoe r) {
        result = std::move(r);
        done.store(true, std::memory_order_release);
      };
    }

    void PumpUntilDone(pp::mesh::test::AmpMeshTripleHarness& harness, const size_t max_rounds = 800) {
      harness.PumpUntil([this] { return done.load(std::memory_order_acquire); }, max_rounds);
      ASSERT_TRUE(done.load(std::memory_order_acquire)) << "bridge completion timed out";
    }
  };

  std::unique_ptr<pp::mesh::test::AmpMeshTripleHarness> harness_;
  std::unique_ptr<CircuitRelayServer> relay_;
  std::unique_ptr<CircuitClientCoordinator> client_;
  std::unique_ptr<CircuitClientCoordinator> client_b_;
  std::shared_ptr<pp::amp::ChannelSession> target_session_;
  std::mutex target_mu_;
  bool target_got_ = false;
  std::vector<uint8_t> target_received_;
};

TEST_F(CircuitRelayServerClientTest, BridgeForwardsPayload) {
  ArmTargetReader();

  CircuitBridgeTarget target;
  target.target_multiaddr = harness_->ma_b;
  target.target_peer_id = harness_->peer_id_b;
  target.target_protocol = kAmpBridgeTargetProtocol;

  BridgeWait wait;
  auto id = client_->StartBridge("relay", target, {}, {}, wait.Fn(), 8000);
  ASSERT_TRUE(id);
  wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(wait.result) << wait.result.error().message;
  ASSERT_TRUE(wait.result) << wait.result.error().message;
  ASSERT_TRUE(wait.result->session);

  const std::vector<uint8_t> payload = {'c', 'i', 'r', 'c', 'u', 'i', 't'};
  ASSERT_TRUE(wait.result->session->Send(payload));
  harness_->PumpUntil([this] {
    std::lock_guard lock(target_mu_);
    return target_got_;
  });
  {
    std::lock_guard lock(target_mu_);
    ASSERT_TRUE(target_got_);
    EXPECT_EQ(target_received_, payload);
  }
  // Answered: neither end's request holds the relay link up any more (what the bridge carries would, by its tier).
  EXPECT_EQ(harness_->runtime_a->SnapshotByDialKey("relay").keepalive_tier, pp::amp::KeepaliveTier::None);
  const auto dialer_links = harness_->runtime_r->LinksOfPeer(harness_->peer_id_a);
  ASSERT_FALSE(dialer_links.empty());
  EXPECT_EQ(dialer_links.front().keepalive_tier, pp::amp::KeepaliveTier::None);
}

// A bridged tunnel leaves the client's table when its channel ends (it used to stay until Stop:
// the close decision ignores finished tunnels).
TEST_F(CircuitRelayServerClientTest, BridgedTunnelIsReleasedWhenItsChannelEnds) {
  ArmTargetReader();
  CircuitBridgeTarget target;
  target.target_multiaddr = harness_->ma_b;
  target.target_peer_id = harness_->peer_id_b;
  target.target_protocol = kAmpBridgeTargetProtocol;
  for (int round = 0; round < 3; ++round) {
    BridgeWait wait;
    ASSERT_TRUE(client_->StartBridge("relay", target, {}, {}, wait.Fn(), 8000));
    wait.PumpUntilDone(*harness_);
    ASSERT_TRUE(wait.result && wait.result->session);
    EXPECT_EQ(client_->TunnelCount(), 1u);
    wait.result->session->Close();
    harness_->PumpUntil([this] { return client_->TunnelCount() == 0; });
    EXPECT_EQ(client_->TunnelCount(), 0u) << "round " << round;
  }
}

// The relay registers a dialer-supplied target it did not know for that bridge only, and forgets
// it when the tunnel ends — otherwise its dial book kept one entry per target peer id requested.
TEST_F(CircuitRelayServerClientTest, RelayForgetsATargetEndpointItRegisteredForOneBridge) {
  ArmTargetReader();
  harness_->runtime_r->UnregisterEndpoint(harness_->peer_id_b); // the relay does not know the target
  CircuitBridgeTarget target;
  target.target_multiaddr = harness_->ma_b;
  target.target_peer_id = harness_->peer_id_b;
  target.target_protocol = kAmpBridgeTargetProtocol;
  BridgeWait wait;
  ASSERT_TRUE(client_->StartBridge("relay", target, {}, {}, wait.Fn(), 8000));
  wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(wait.result && wait.result->session);
  EXPECT_TRUE(harness_->runtime_r->GetLinkSnapshot(harness_->peer_id_b).has_endpoint);
  wait.result->session->Close();
  harness_->PumpUntil([this] { return !harness_->runtime_r->GetLinkSnapshot(harness_->peer_id_b).has_endpoint; });
  EXPECT_FALSE(harness_->runtime_r->GetLinkSnapshot(harness_->peer_id_b).has_endpoint);
}

// A target the relay holds only an address booked behind for (appended, v16.37) is not known to it: the bridge's
// registration of the target is the bridge's own, and goes when the tunnel ends; the booked address stays (Amp v10.4).
TEST_F(CircuitRelayServerClientTest, RelayForgetsATargetItHeldOnlyBookedBehind) {
  ArmTargetReader();
  harness_->runtime_r->UnregisterEndpoint(harness_->peer_id_b);
  pp::adp::IpEndpoint dead = harness_->addr_b;
  dead.port = static_cast<uint16_t>(dead.port + 1);
  const std::string booked = *pp::amp::FormatAdpMultiaddr(dead, harness_->peer_id_b);
  ASSERT_TRUE(harness_->runtime_r->AppendEndpoint(harness_->peer_id_b, booked).valueOr(false));
  CircuitBridgeTarget target;
  target.target_multiaddr = harness_->ma_b;
  target.target_peer_id = harness_->peer_id_b;
  target.target_protocol = kAmpBridgeTargetProtocol;
  BridgeWait wait;
  ASSERT_TRUE(client_->StartBridge("relay", target, {}, {}, wait.Fn(), 8000));
  wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(wait.result && wait.result->session);
  EXPECT_TRUE(harness_->runtime_r->GetLinkSnapshot(harness_->peer_id_b).has_own_endpoint);
  wait.result->session->Close();
  harness_->PumpUntil([this] { return !harness_->runtime_r->GetLinkSnapshot(harness_->peer_id_b).has_own_endpoint; });
  EXPECT_FALSE(harness_->runtime_r->GetLinkSnapshot(harness_->peer_id_b).has_own_endpoint)
      << "forgotten with the tunnel";
  EXPECT_EQ(harness_->runtime_r->PreferredMultiaddr(harness_->peer_id_b), std::optional<std::string>(booked))
      << "the booked address stays";
}

TEST_F(CircuitRelayServerClientTest, BridgeForwardsReversePayload) {
  ArmTargetReader();

  std::mutex client_mu;
  bool client_got = false;
  std::vector<uint8_t> client_received;

  CircuitBridgeTarget target;
  target.target_multiaddr = harness_->ma_b;
  target.target_peer_id = harness_->peer_id_b;
  target.target_protocol = kAmpBridgeTargetProtocol;

  BridgeWait wait;
  auto id = client_->StartBridge(
      "relay", target,
      [&](Roe<std::vector<uint8_t>> frame) {
        if (!frame) {
          return false;
        }
        std::lock_guard lock(client_mu);
        client_received = *frame;
        client_got = true;
        return true;
      },
      {}, wait.Fn(), 8000);
  ASSERT_TRUE(id);
  wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(wait.result) << wait.result.error().message;
  ASSERT_TRUE(wait.result) << wait.result.error().message;

  harness_->PumpUntil([this] { return static_cast<bool>(target_session_); });
  ASSERT_TRUE(target_session_);

  const std::vector<uint8_t> payload = {'b', 'a', 'c', 'k'};
  ASSERT_TRUE(target_session_->Send(payload));
  harness_->PumpUntil([&] {
    std::lock_guard lock(client_mu);
    return client_got;
  });
  {
    std::lock_guard lock(client_mu);
    ASSERT_TRUE(client_got);
    EXPECT_EQ(client_received, payload);
  }
}

TEST_F(CircuitRelayServerClientTest, StrangerRefusedWhenContactsOnly) {
  CircuitRelayAdmissionPolicy policy;
  policy.serve_scope_mask = kRelayScopeLinkSiteSocial;
  policy.contact_peer_ids = {"not-the-client"};
  relay_->SetAdmissionPolicy(std::move(policy));

  CircuitBridgeTarget target;
  target.target_multiaddr = harness_->ma_b;
  target.target_peer_id = harness_->peer_id_b;
  target.target_protocol = kAmpBridgeTargetProtocol;

  BridgeWait wait;
  auto id = client_->StartBridge("relay", target, {}, {}, wait.Fn(), 5000);
  ASSERT_TRUE(id);
  wait.PumpUntilDone(*harness_);
  ASSERT_FALSE(wait.result);
  EXPECT_EQ(wait.result.error().GetCode(), CircuitTunnelErr::RelayRefused) << wait.result.error().message;
}

// A peer-id-only bridge to a peer not parked on the relay: the relay says so by its code — the
// dialer retries that relay once (the answerer may still be parking), never by reading text.
TEST_F(CircuitRelayServerClientTest, ABridgeToAPeerNotParkedSaysSoByItsCode) {
  // The operator sees this refusal by name, not hidden in the admitted count.
  auto& not_reserved = pp::MetricsRegistry::Global().Counter(
      "pp_circuit_relay_bridge_failures_total",
      "Admitted circuit relay bridges that failed, by the refusal the dialer heard.",
      {{"reason", "target_not_reserved"}});
  // The relay waits for the target on real time (its far-leg deadline), and its tick is due on the harness
  // clock: that clock follows real time here, or a slow loop (macOS and Windows sleep a timer tick) never reached
  // the tick's due time while the deadline passed.
  const auto drive = [this](const std::function<bool()>& done, const std::chrono::milliseconds within) {
    const auto start = std::chrono::steady_clock::now();
    auto last_pump = start;
    int64_t advanced_ms = 0;
    int64_t longest_gap_ms = 0;
    while (!done() && std::chrono::steady_clock::now() < start + within) {
      const auto now = std::chrono::steady_clock::now();
      longest_gap_ms = std::max<int64_t>(
          longest_gap_ms, std::chrono::duration_cast<std::chrono::milliseconds>(now - last_pump).count());
      last_pump = now;
      harness_->PumpAll();
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      const int64_t elapsed_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
      if (elapsed_ms > advanced_ms) {
        harness_->clock->Advance(elapsed_ms - advanced_ms);
        advanced_ms = elapsed_ms;
      }
    }
    return longest_gap_ms;
  };
  CircuitBridgeTarget target;
  target.target_peer_id = "12D3KooWNobodyParkedHere";
  target.target_protocol = kAmpBridgeTargetProtocol;
  // Both deadlines run on real time and are checked only when the loop pumps: a loop stalled across the relay's
  // slack (its far-leg wait ends that much before the dialer's deadline) lets the dialer's tick run first, and the
  // dialer hears its own timeout. Such an ask is said, with the stall's length, and asked once more; never twice.
  for (int ask = 1; ask <= 2; ++ask) {
    const uint64_t not_reserved_before = not_reserved.Value();
    BridgeWait wait;
    ASSERT_TRUE(client_->StartBridge("relay", target, {}, {}, wait.Fn(), 2000));
    const int64_t longest_gap_ms =
        drive([&wait] { return wait.done.load(std::memory_order_acquire); }, std::chrono::seconds(5));
    ASSERT_TRUE(wait.done.load(std::memory_order_acquire));
    ASSERT_FALSE(wait.result);
    const bool stalled = longest_gap_ms >= kCircuitServeDialFarLegDeadlineSlackMs;
    if (ask == 1 && stalled && wait.result.error().GetCode() == CircuitTunnelErr::Timeout) {
      std::cout << "[stall] the loop stalled " << longest_gap_ms << " ms (the relay's slack is "
                << kCircuitServeDialFarLegDeadlineSlackMs << " ms): the dialer heard its own timeout; asked once more"
                << std::endl;
      drive([] { return false; },
            std::chrono::milliseconds(300)); // the first ask's relay side ends before the second's count is read
      continue;
    }
    EXPECT_EQ(wait.result.error().GetCode(), CircuitTunnelErr::TargetNotReserved)
        << wait.result.error().message << " (longest gap between pumps " << longest_gap_ms << " ms)";
    EXPECT_EQ(not_reserved.Value(), not_reserved_before + 1);
    break;
  }
}

// A bridge the relay holds past a cold link's liveness window (Amp's 5 s; the far-leg wait is 6 s) still gets its
// answer: both ends hold the dialer's link to the relay warm while the request waits, and let it go once answered. Before,
// a dialer that did not park lost that link at 5 s and heard "channel closed", not target_not_reserved (found by a serving node's lab).
TEST_F(CircuitRelayServerClientTest, ABridgeHeldPastAColdLinksLivenessStillGetsItsAnswer) {
  CircuitBridgeTarget target;
  target.target_peer_id = "12D3KooWNobodyParkedHereEither";
  target.target_protocol = kAmpBridgeTargetProtocol;
  BridgeWait wait;
  // The relay holds it ~2.25 s of real time (the tunnel's deadline less its slack); Amp's clock runs three times as
  // fast, so a cold link would be past its 5 s window by then.
  ASSERT_TRUE(client_->StartBridge("relay", target, {}, {}, wait.Fn(), 3000));
  const auto relay_link_tier = [&] { return harness_->runtime_a->SnapshotByDialKey("relay").keepalive_tier; };
  const auto dialer_link_tier = [&] {
    const auto links = harness_->runtime_r->LinksOfPeer(harness_->peer_id_a);
    return links.empty() ? pp::amp::KeepaliveTier::None : links.front().keepalive_tier;
  };
  bool held_on_both_ends = false;
  const auto start = std::chrono::steady_clock::now();
  const auto until = start + std::chrono::seconds(6);
  int64_t advanced_ms = 0;
  while (!wait.done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < until) {
    harness_->PumpAll();
    held_on_both_ends = held_on_both_ends || (relay_link_tier() == pp::amp::KeepaliveTier::Warm &&
                                              dialer_link_tier() == pp::amp::KeepaliveTier::Warm);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const int64_t elapsed_ms =
        3 * std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    if (elapsed_ms > advanced_ms) {
      harness_->clock->Advance(elapsed_ms - advanced_ms);
      advanced_ms = elapsed_ms;
    }
  }
  ASSERT_TRUE(wait.done.load(std::memory_order_acquire));
  EXPECT_GT(advanced_ms, 5000) << "Amp's clock passed a cold link's liveness window while the request waited";
  EXPECT_TRUE(held_on_both_ends) << "the dialer and the relay each hold the link while the request waits";
  ASSERT_FALSE(wait.result);
  EXPECT_EQ(wait.result.error().GetCode(), CircuitTunnelErr::TargetNotReserved) << wait.result.error().message;
}

// The far leg opens with the relay's identity, so a bridge reaches only what circuits are for.
TEST_F(CircuitRelayServerClientTest, ABridgeToAProtocolCircuitsAreNotForIsRefused) {
  CircuitBridgeTarget target;
  target.target_multiaddr = harness_->ma_b;
  target.target_peer_id = harness_->peer_id_b;
  target.target_protocol = "/pp-mesh/dht/1.0.0";
  BridgeWait wait;
  ASSERT_TRUE(client_->StartBridge("relay", target, {}, {}, wait.Fn(), 5000));
  wait.PumpUntilDone(*harness_);
  ASSERT_FALSE(wait.result);
  EXPECT_EQ(wait.result.error().GetCode(), CircuitTunnelErr::RelayRefused) << wait.result.error().message;
}

// One dialer cannot make the relay dial address after address.
TEST_F(CircuitRelayServerClientTest, NewTargetAddressesFromOneDialerAreRateLimited) {
  size_t refused_busy = 0;
  for (size_t i = 0; i < kCircuitMaxNewTargetsPerDialerPerMinute + 2; ++i) {
    CircuitBridgeTarget target;
    target.target_multiaddr = harness_->ma_b;
    target.target_peer_id = harness_->peer_id_b;
    target.target_protocol = kAmpBridgeTargetProtocol;
    BridgeWait wait;
    ASSERT_TRUE(client_->StartBridge("relay", target, {}, {}, wait.Fn(), 5000));
    wait.PumpUntilDone(*harness_);
    if (!wait.result && wait.result.error().GetCode() == CircuitTunnelErr::RelayBusy) {
      ++refused_busy;
    }
  }
  EXPECT_EQ(refused_busy, 2u) << "the ones past the minute's share";
}

// A dialer's timeout is a wish, bounded; and the allowlist / bounds are pure.
TEST(CircuitBundleLogicLimitsTest, TimeoutsAreBoundedAndProtocolsAllowListed) {
  EXPECT_EQ(CircuitRequestTimeoutMs(std::nullopt, 8000, 30000), 8000);
  EXPECT_EQ(CircuitRequestTimeoutMs(0, 8000, 30000), 8000);
  EXPECT_EQ(CircuitRequestTimeoutMs(12000, 8000, 30000), 12000);
  EXPECT_EQ(CircuitRequestTimeoutMs(2'000'000'000, 8000, 30000), 30000);
  EXPECT_TRUE(CircuitTargetProtocolAllowed(pp::amp::kAmpCircuitCarrierProtocolId));
  EXPECT_FALSE(CircuitTargetProtocolAllowed(kMediaRelayProtocolId))
      << "a hop behind a circuit is reached by a nested link";
  EXPECT_TRUE(CircuitTargetProtocolAllowed(kCircuitRelayProtocolId));
  EXPECT_TRUE(CircuitTargetProtocolAllowed("/test/node-probe-bridge/1.0.0"));
  EXPECT_FALSE(CircuitTargetProtocolAllowed("/pp-mesh/dht/1.0.0"));
  EXPECT_FALSE(CircuitTargetProtocolAllowed(""));
}

TEST_F(CircuitRelayServerClientTest, ReserveThenBridge) {
  ArmTargetReader();

  // B parks on R first (double-NAT answerer pattern).
  {
    BridgeWait reserve_wait;
    auto rid = client_b_->StartReserve("relay", reserve_wait.Fn(), 15000);
    ASSERT_TRUE(rid);
    reserve_wait.PumpUntilDone(*harness_);
    ASSERT_TRUE(reserve_wait.result) << reserve_wait.result.error().message;
    ASSERT_TRUE(reserve_wait.result) << reserve_wait.result.error().message;
    EXPECT_EQ(client_b_->Phase(rid), CircuitTunnelPhase::Reserved);
  }

  CircuitBridgeTarget target;
  target.target_multiaddr = harness_->ma_b;
  target.target_peer_id = harness_->peer_id_b;
  target.target_protocol = kAmpBridgeTargetProtocol;

  BridgeWait wait;
  auto id = client_->StartBridge("relay", target, {}, {}, wait.Fn(), 8000);
  ASSERT_TRUE(id);
  wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(wait.result) << wait.result.error().message;
  ASSERT_TRUE(wait.result) << wait.result.error().message;

  const std::vector<uint8_t> payload = {'r', 'e', 's', 'v'};
  ASSERT_TRUE(wait.result->session->Send(payload));
  harness_->PumpUntil([this] {
    std::lock_guard lock(target_mu_);
    return target_got_;
  });
  {
    std::lock_guard lock(target_mu_);
    ASSERT_TRUE(target_got_);
    EXPECT_EQ(target_received_, payload);
  }
}

// The operator's capacity is the park's 1.0: one reservation fills a relay sized for one, and the next
// answerer hears full and parks elsewhere.
TEST_F(CircuitRelayServerClientTest, ARelayParksAsManyAsItsCapacity) {
  ServiceLoadMonitor load;
  relay_->SetLoadMonitor(&load);
  relay_->SetCapacity(1, 0);
  BridgeWait first;
  ASSERT_TRUE(client_b_->StartReserve("relay", first.Fn(), 15000));
  first.PumpUntilDone(*harness_);
  ASSERT_TRUE(first.result) << first.result.error().message;

  BridgeWait second;
  ASSERT_TRUE(client_->StartReserve("relay", second.Fn(), 15000));
  second.PumpUntilDone(*harness_);
  ASSERT_FALSE(second.result) << "a full relay parks no one more";
  EXPECT_EQ(second.result.error().GetCode(), CircuitTunnelErr::RelayBusy) << second.result.error().message;
  EXPECT_DOUBLE_EQ(load.Pressure(MeshService::Park), 1.0) << "a request reads the relay's pressure as it arrives";
  EXPECT_EQ(load.Level(MeshService::Park), ServiceLoad::Full);
}

// A park's reply says the node's other levels too: a phone parked on a hop full of group calls knows it before it
// plans one there.
TEST_F(CircuitRelayServerClientTest, AParkReplySaysTheHopsGroupCallLevel) {
  ServiceLoadMonitor load;
  load.SetServed(MeshService::Park, true);
  load.SetServed(MeshService::Relay, true);
  load.SetServed(MeshService::MediaRelay, true);
  load.SetPressure(MeshService::MediaRelay, "sessions", 1.0);
  relay_->SetLoadMonitor(&load);
  PeerLoadBook book;
  client_b_->SetPeerLoadBook(&book);
  BridgeWait reserve;
  ASSERT_TRUE(client_b_->StartReserve("relay", reserve.Fn(), 15000));
  reserve.PumpUntilDone(*harness_);
  ASSERT_TRUE(reserve.result) << reserve.result.error().message;
  const int64_t now = PeerLoadBook::NowMs();
  EXPECT_EQ(book.Load("relay", MeshService::Park, now), ServiceLoad::Open);
  EXPECT_EQ(book.Load("relay", MeshService::MediaRelay, now), ServiceLoad::Full);
}

// The last park held on a relay ended, not by our cancel (the relay crashed or restarted; here its link drops): what
// the relay said of its park is forgotten — a restarted relay holds nothing, and a phone must not skip it for the
// 2 min an old "full" stays fresh. A renewal overlaps the park it replaces, so it keeps the level.
TEST_F(CircuitRelayServerClientTest, AParkLostWithItsLinkForgetsTheRelaysParkLevel) {
  ServiceLoadMonitor load;
  load.SetServed(MeshService::Park, true);
  load.SetPressure(MeshService::Park, "cpu", 0.8); // busy: a level the client keeps
  relay_->SetLoadMonitor(&load);
  PeerLoadBook book;
  client_b_->SetPeerLoadBook(&book);
  for (int round = 0; round < 2; ++round) { // the second is a renewal on the live link
    BridgeWait reserve;
    ASSERT_TRUE(client_b_->StartReserve("relay", reserve.Fn(), 15000));
    reserve.PumpUntilDone(*harness_);
    ASSERT_TRUE(reserve.result) << reserve.result.error().message;
    harness_->PumpAll();
    EXPECT_EQ(book.Load("relay", MeshService::Park, PeerLoadBook::NowMs()), ServiceLoad::Busy) << "round " << round;
  }
  ASSERT_GT(harness_->runtime_b->RequestDropLink("relay"), 0u);
  harness_->PumpUntil([&] { return client_b_->ParkedRelayCount() == 0; }, 400);
  ASSERT_EQ(client_b_->ParkedRelayCount(), 0u);
  EXPECT_EQ(book.Load("relay", MeshService::Park, PeerLoadBook::NowMs()), ServiceLoad::Unknown)
      << "the park ended with its link: its level is from before";
}

// Dogfood 2026-09-24: a cold relay link idled past the 5 s ADP liveness window and was evicted
// with the answerer's reservation ("Couldn't connect"). Held reservations keep the relay link hot.
TEST_F(CircuitRelayServerClientTest, ReserveKeepsRelayLinkHotUntilReleased) {
  EXPECT_EQ(client_b_->ParkedRelayCount(), 0u);
  std::atomic<int> parked_changes{0};
  client_b_->SetOnParkedChanged([&parked_changes]() { parked_changes.fetch_add(1); });
  BridgeWait reserve_wait;
  auto rid = client_b_->StartReserve("relay", reserve_wait.Fn(), 15000);
  ASSERT_TRUE(rid);
  reserve_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(reserve_wait.result) << reserve_wait.result.error().message;
  ASSERT_TRUE(reserve_wait.result) << reserve_wait.result.error().message;
  ASSERT_EQ(client_b_->Phase(rid), CircuitTunnelPhase::Reserved);

  EXPECT_EQ(client_b_->ParkedRelayCount(), 1u) << "a held reservation is parking";
  harness_->PumpAll();
  EXPECT_EQ(client_b_->ParkedRelays(), std::vector<std::string>{"relay"}) << "what a callee advertises (H013)";
  EXPECT_EQ(parked_changes.load(), 1);

  auto relay_link = harness_->runtime_b->SnapshotByDialKey("relay");
  ASSERT_TRUE(relay_link.handle.valid());
  EXPECT_EQ(relay_link.keepalive_tier, pp::amp::KeepaliveTier::Hot);

  // Past the ADP liveness window on the Amp clock: a cold link would be evicted here.
  for (int i = 0; i < 28; ++i) {
    harness_->clock->Advance(250);
    harness_->PumpAll();
  }
  EXPECT_TRUE(harness_->runtime_b->IsConnected("relay")) << "reserved relay link must not idle out";
  EXPECT_EQ(client_b_->Phase(rid), CircuitTunnelPhase::Reserved);

  client_b_->CancelTunnel(rid);
  harness_->PumpAll();
  EXPECT_EQ(client_b_->ParkedRelayCount(), 0u);
  EXPECT_TRUE(client_b_->ParkedRelays().empty());
  EXPECT_EQ(parked_changes.load(), 2) << "told when it is held and when it is released";
  // Released: back to the cold lifecycle (may already be evicted — the relay never talks first).
  relay_link = harness_->runtime_b->SnapshotByDialKey("relay");
  EXPECT_TRUE(!relay_link.handle.valid() || relay_link.keepalive_tier == pp::amp::KeepaliveTier::None)
      << "released reservation must drop the hot tier";
}

TEST_F(CircuitRelayServerClientTest, ReserveThenBridgePeerIdOnly) {
  // Nested call-media: dialer sends peer-id-only. Relay must accept a Connected/reserved
  // target without a dial-book multiaddr (dogfooding).
  ArmTargetReader();

  {
    BridgeWait reserve_wait;
    auto rid = client_b_->StartReserve("relay", reserve_wait.Fn(), 15000);
    ASSERT_TRUE(rid);
    reserve_wait.PumpUntilDone(*harness_);
    ASSERT_TRUE(reserve_wait.result) << reserve_wait.result.error().message;
    ASSERT_TRUE(reserve_wait.result) << reserve_wait.result.error().message;
  }
  // Link may be keyed as alias/inbound — IsConnected(peer_id) only checks exact key.
  harness_->PumpUntil([this] { return harness_->runtime_r->LinksOfPeer(harness_->peer_id_b).size() > 0; });
  ASSERT_GT(harness_->runtime_r->LinksOfPeer(harness_->peer_id_b).size(), 0u);
  // Drop dial-book entry if any — peer-id-only must not depend on RegisterEndpoint.
  // The relay keeps its book; omit MA in the bridge request instead.

  CircuitBridgeTarget target;
  target.target_peer_id = harness_->peer_id_b;
  target.target_protocol = kAmpBridgeTargetProtocol;
  ASSERT_TRUE(target.target_multiaddr.empty());

  BridgeWait wait;
  auto id = client_->StartBridge("relay", target, {}, {}, wait.Fn(), 8000);
  ASSERT_TRUE(id);
  wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(wait.result) << wait.result.error().message
                           << " peer-id-only bridge must succeed when target is reserved/Connected";

  const std::vector<uint8_t> payload = {'p', 'i', 'd'};
  ASSERT_TRUE(wait.result->session->Send(payload));
  harness_->PumpUntil([this] {
    std::lock_guard lock(target_mu_);
    return target_got_;
  });
  {
    std::lock_guard lock(target_mu_);
    ASSERT_TRUE(target_got_);
    EXPECT_EQ(target_received_, payload);
  }
}

TEST_F(CircuitRelayServerClientTest, AbortInflightKeepsStartedAndAllowsNewReserve) {
  // Abort Invalidates PostIo ticket only — lifetime IoTick/handler Bind must survive.
  ASSERT_TRUE(client_->IsStarted());
  client_->AbortInflight();
  EXPECT_TRUE(client_->IsStarted());

  std::atomic<bool> finished{false};
  CircuitClientCoordinator::BridgeRoe result =
      CircuitClientCoordinator::Failure::Of(CircuitTunnelErr::Generic, "unset");
  auto id = client_->StartReserve(
      "relay",
      [&](CircuitClientCoordinator::BridgeRoe r) {
        result = std::move(r);
        finished.store(true, std::memory_order_release);
      },
      8000);
  ASSERT_TRUE(id) << "StartReserve must still post after Abort while Started";
  harness_->PumpUntil([&] { return finished.load(std::memory_order_acquire); });
  ASSERT_TRUE(finished.load(std::memory_order_acquire));
  ASSERT_TRUE(result) << result.error().message;
}

TEST_F(CircuitRelayServerClientTest, StopRejectsNewStartReserve) {
  client_->Stop();
  EXPECT_FALSE(client_->IsStarted());
  std::atomic<bool> finished{false};
  CircuitClientCoordinator::BridgeRoe result =
      CircuitClientCoordinator::Failure::Of(CircuitTunnelErr::Generic, "unset");
  auto id = client_->StartReserve(
      "relay",
      [&](CircuitClientCoordinator::BridgeRoe r) {
        result = std::move(r);
        finished.store(true, std::memory_order_release);
      },
      8000);
  EXPECT_FALSE(id);
  harness_->PumpUntil([&] { return finished.load(std::memory_order_acquire); });
  ASSERT_TRUE(finished.load(std::memory_order_acquire));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().GetCode(), CircuitTunnelErr::NotStarted);
}

// A bridge request names where the target is: the requester's word, which the relay registers unproved (docs/
// PEER_REACH.md § 4.2a). Naming a dead address for a peer the relay knows leaves that peer up: the relay's dial
// moves on to the address it knows, and no dial fails. And when the peer is silent too, the dial that failed tried
// only the address the relay knows as proved, not the one named.
TEST_F(CircuitRelayServerClientTest, ATargetAddressTheRequesterNamesIsNotProvedAtTheRelay) {
  ArmTargetReader();
  pp::adp::IpEndpoint dead = harness_->addr_b;
  dead.port = static_cast<uint16_t>(dead.port + 1);
  const std::string named = *pp::amp::FormatAdpMultiaddr(dead, harness_->peer_id_b); // nobody there
  std::vector<pp::amp::LinkEvent> failed;                                            // the relay's failed dials to B
  (void)harness_->runtime_r->AddLinkEventListener([&](const pp::amp::LinkEvent& event) {
    if (event.kind == pp::amp::LinkEvent::Kind::DialFailed && event.peer_id == harness_->peer_id_b) {
      failed.push_back(event);
    }
  });
  CircuitBridgeTarget target;
  target.target_multiaddr = named;
  target.target_peer_id = harness_->peer_id_b;
  target.target_protocol = kAmpBridgeTargetProtocol;

  BridgeWait up;
  ASSERT_TRUE(client_->StartBridge("relay", target, {}, {}, up.Fn(), 8000));
  up.PumpUntilDone(*harness_, 20'000);
  ASSERT_TRUE(up.result && up.result->session) << (up.result ? "" : up.result.error().message);
  EXPECT_TRUE(failed.empty()) << "reached where the relay knows it: no failure to mark it by";
  up.result->session->Close();
  (void)harness_->runtime_r->RequestDropLink(harness_->peer_id_b);
  harness_->PumpUntil([&] { return !harness_->runtime_r->IsConnectedToPeerId(harness_->peer_id_b); });
  ASSERT_FALSE(harness_->runtime_r->IsConnectedToPeerId(harness_->peer_id_b));

  // B goes silent (its node is not run): the named address and the known one both fail.
  BridgeWait down;
  ASSERT_TRUE(client_->StartBridge("relay", target, {}, {}, down.Fn(), 8000));
  for (int round = 0; round < 20'000 && !down.done.load(std::memory_order_acquire); ++round) {
    harness_->clock->Advance(1);
    harness_->runtime_a->Pump();
    harness_->runtime_r->Pump();
    harness_->runtime_a->Tick();
    harness_->runtime_r->Tick();
  }
  ASSERT_TRUE(down.done.load(std::memory_order_acquire));
  EXPECT_FALSE(down.result);
  ASSERT_FALSE(failed.empty()) << "the relay's dial to B failed";
  for (const pp::amp::LinkEvent& event : failed) {
    EXPECT_EQ(std::count(event.proved_addresses_tried.begin(), event.proved_addresses_tried.end(), named), 0)
        << "the named address is not proved";
    EXPECT_EQ(event.proved_addresses_tried, std::vector<std::string>{harness_->ma_b}) << "the one the relay knows is";
  }
}

} // namespace
} // namespace pp::mesh
