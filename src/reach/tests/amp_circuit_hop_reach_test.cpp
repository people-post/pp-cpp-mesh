// AmpCircuitHopReach's dial policy, counted on the chat port it dials through (internal since v12, so the locks live
// here; a consumer kept them while the port was public): a three-peer bench (A dials, R relays, B is the target).
#include "mesh/reach/AmpCircuitHopReach.h"

#include "mesh/host/ChatPeerLinks.h"
#include "mesh/host/MeshPorts.h"
#include "mesh/l4/circuit/client/AmpCircuitHopRegistry.h"
#include "mesh/l4/circuit/client/CircuitClientCoordinator.h"
#include "mesh/l4/circuit/CircuitHopAttemptBudget.h"
#include "mesh/l4/circuit/serve/CircuitRelayServer.h"
#include "mesh/l4/shared/L4ProtocolIds.h"
#include "mesh/testing/mesh_triple_harness.h"
#include "mesh/types/MeshHopDial.h"
#include "crypto/MlDsa.h"
#include "mesh/testing/mesh_harness_support.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pp::mesh {
namespace {

/** Every call to `inner`, passed through: a fake overrides what it counts or changes. */
class ForwardingChatPeerLinks : public IChatPeerLinks {
public:
  explicit ForwardingChatPeerLinks(IChatPeerLinks& inner) : inner_(inner) {}

  std::optional<std::string> PreferredMultiaddr(const std::string& peer_id) const override {
    return inner_.PreferredMultiaddr(peer_id);
  }
  Roe<void> RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    return inner_.RegisterEndpoint(peer_key, multiaddr);
  }
  Roe<bool> AppendEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    return inner_.AppendEndpoint(peer_key, multiaddr);
  }
  bool RemoveEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    return inner_.RemoveEndpoint(peer_key, multiaddr);
  }
  void EnsureAssociation(const std::string& peer_key, LinkCb on_complete) override {
    inner_.EnsureAssociation(peer_key, std::move(on_complete));
  }
  void OpenChannel(const std::string& peer_key, const std::string& protocol_id, pp::amp::ChannelPolicy policy,
                   ChannelCb on_complete) override {
    inner_.OpenChannel(peer_key, protocol_id, std::move(policy), std::move(on_complete));
  }
  void EstablishNestedOverCarrier(const std::string& peer_key, std::shared_ptr<pp::amp::ChannelSession> carrier,
                                  bool initiator, LinkCb on_complete) override {
    inner_.EstablishNestedOverCarrier(peer_key, std::move(carrier), initiator, std::move(on_complete));
  }
  void AddNestedCarrier(const std::string& peer_key, const pp::amp::TrafficTier tier,
                        std::shared_ptr<pp::amp::ChannelSession> carrier) override {
    inner_.AddNestedCarrier(peer_key, tier, std::move(carrier));
  }
  std::optional<bool> NestedPeerTakesCarrierTiers(const std::string& peer_key) override {
    return inner_.NestedPeerTakesCarrierTiers(peer_key);
  }
  void SetProtocolHandler(const std::string& protocol_id, ProtocolHandler handler) override {
    inner_.SetProtocolHandler(protocol_id, std::move(handler));
  }
  void RemoveProtocolHandler(const std::string& protocol_id) override { inner_.RemoveProtocolHandler(protocol_id); }
  MeshPeerLinkSnapshot GetLinkSnapshot(const std::string& peer_key) const override {
    return inner_.GetLinkSnapshot(peer_key);
  }
  pp::amp::LinkSnapshotEx SnapshotByPeerId(const std::string& peer_id) const override {
    return inner_.SnapshotByPeerId(peer_id);
  }
  bool IsConnectedRelayed(const std::string& peer_id) const override { return inner_.IsConnectedRelayed(peer_id); }
  bool IsConnected(const std::string& peer_key) const override { return inner_.IsConnected(peer_key); }
  bool IsReachable(const std::string& peer_id) const override { return inner_.IsReachable(peer_id); }
  void MarkWarm(const std::string& peer_key) override { inner_.MarkWarm(peer_key); }
  void ClearWarm(const std::string& peer_key) override { inner_.ClearWarm(peer_key); }
  void ClearDialBackoff(const std::string& peer_key) override { inner_.ClearDialBackoff(peer_key); }
  void AbortInflightDial(const std::string& peer_key) override { inner_.AbortInflightDial(peer_key); }
  void DropLink(const std::string& peer_key) override { inner_.DropLink(peer_key); }
  void VerifyLink(const std::string& peer_key, std::chrono::milliseconds heard_within,
                  std::function<void(bool alive)> done) override {
    inner_.VerifyLink(peer_key, heard_within, std::move(done));
  }
  void WhenChannelOpen(const std::string& peer_key, uint32_t channel_id, int64_t deadline_ms,
                       std::function<void(bool ok)> done) override {
    inner_.WhenChannelOpen(peer_key, channel_id, deadline_ms, std::move(done));
  }
  std::shared_ptr<pp::amp::ChannelSession> BindChannel(const std::string& peer_key, uint32_t channel_id,
                                                       pp::amp::ChannelPolicy policy,
                                                       pp::amp::ChannelSession::FrameHandler on_frame,
                                                       pp::amp::ChannelSession::ClosedCallback on_closed) override {
    return inner_.BindChannel(peer_key, channel_id, std::move(policy), std::move(on_frame), std::move(on_closed));
  }
  std::shared_ptr<pp::amp::ChannelSession> BindChannelOnLink(
      pp::amp::LinkHandle link, uint32_t channel_id, pp::amp::ChannelPolicy policy,
      pp::amp::ChannelSession::FrameHandler on_frame, pp::amp::ChannelSession::ClosedCallback on_closed) override {
    return inner_.BindChannelOnLink(link, channel_id, std::move(policy), std::move(on_frame), std::move(on_closed));
  }

private:
  IChatPeerLinks& inner_;
};

/**
 * hard-w5 Phase-2 policy locks for AmpCircuitHopReach:
 * - nested call-media must not PreferredMultiaddr the *target* (private punch MA poison);
 *   relay Preferred may be read to skip undialable wildcard bind (dogfooding)
 * - must not EnsureAssociation on a known-but-undialable endpoint before circuit
 * - relay lookup by PeerId (not only alias "hop"/"relay") must work when that key has an endpoint
 * - CollectDialableCircuitRelayIds must not RegisterEndpoint private hop MAs over public Preferred
 * - StartBridge must skip relays whose Preferred is /ip4/0.0.0.0 (capability ingest poison)
 */
class RecordingChatPeerLinks final : public ForwardingChatPeerLinks {
public:
  using ForwardingChatPeerLinks::ForwardingChatPeerLinks;

  std::optional<std::string> PreferredMultiaddr(const std::string& peer_id) const override {
    ++preferred_multiaddr_calls;
    last_preferred_peer = peer_id;
    return ForwardingChatPeerLinks::PreferredMultiaddr(peer_id);
  }
  void EnsureAssociation(const std::string& peer_key, LinkCb on_complete) override {
    ++ensure_association_calls;
    last_ensure_peer = peer_key;
    ForwardingChatPeerLinks::EnsureAssociation(peer_key, std::move(on_complete));
  }
  void EstablishNestedOverCarrier(const std::string& peer_key, std::shared_ptr<pp::amp::ChannelSession> carrier,
                                  bool initiator, LinkCb on_complete) override {
    ++nested_over_carrier_calls;
    ForwardingChatPeerLinks::EstablishNestedOverCarrier(peer_key, std::move(carrier), initiator,
                                                        std::move(on_complete));
  }
  /** The circuit walk clears a relay's dial backoff right before it bridges (dials) through it. */
  void ClearDialBackoff(const std::string& peer_key) override {
    backoff_cleared.push_back(peer_key);
    ForwardingChatPeerLinks::ClearDialBackoff(peer_key);
  }

  mutable int preferred_multiaddr_calls = 0;
  mutable std::string last_preferred_peer;
  int ensure_association_calls = 0;
  std::string last_ensure_peer;
  int nested_over_carrier_calls = 0;
  std::vector<std::string> backoff_cleared;
};

/** EnsureAssociation answers dial-in-backoff (the poison path a call's direct dial used to hammer); the rest passes. */
class BackoffChatPeerLinks final : public ForwardingChatPeerLinks {
public:
  using ForwardingChatPeerLinks::ForwardingChatPeerLinks;

  void EnsureAssociation(const std::string& peer_key, LinkCb on_complete) override {
    ++ensure_backoff_calls;
    last_ensure_peer = peer_key;
    if (on_complete) {
      on_complete(Failure::Of(Err::DialInBackoff, "amp link: dial in backoff"));
    }
  }

  int ensure_backoff_calls = 0;
  std::string last_ensure_peer;
};

/** A punch that misses at once (expected under dual-NAT): the reach falls through to the nested circuit. */
AmpCircuitHopReach::TryPunchAsync PunchMisses(std::string why) {
  return [why = std::move(why)](const std::string&, PeerReachRole, PunchIntroducerWalk::Done on_done) {
    on_done(PunchIntroducerWalk::Failure::Of(PunchIntroducerWalk::Err::NoPath, why));
  };
}

/** One reach's answer: its code and message kept. */
struct ReachWait {
  std::atomic<bool> done{false};
  std::optional<CircuitReachRoe> result;

  CircuitReachDone Fn() {
    return [this](CircuitReachRoe r) {
      result = std::move(r);
      done.store(true, std::memory_order_release);
    };
  }
  bool Ok() const { return result.has_value() && static_cast<bool>(*result); }
  CircuitReachErr Code() const {
    if (!result) {
      return CircuitReachErr::Generic;
    }
    return *result ? CircuitReachErr::Ok : result->error().GetCode();
  }
  std::string Message() const { return !result ? "pending" : (*result ? "" : result->error().message); }

  void PumpUntilDone(test::AmpMeshTripleHarness& harness, const size_t max_rounds = 2500) {
    harness.PumpUntil([this] { return done.load(std::memory_order_acquire); }, max_rounds);
    ASSERT_TRUE(done.load(std::memory_order_acquire));
  }
};

class AmpCircuitHopReachPolicyTest : public ::testing::Test {
protected:
  void SetUp() override {
    auto created = test::AmpMeshTripleHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
    harness_ = std::move(*created);

    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("relay", harness_->ma_r)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint(harness_->peer_id_r, harness_->ma_r)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint("a", harness_->ma_a)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint("b", harness_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint(harness_->peer_id_b, harness_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_b->RegisterEndpoint("relay", harness_->ma_r)));

    harness_->runtime_a->EnableNestedCarrierAccept(true);
    harness_->runtime_b->EnableNestedCarrierAccept(true);

    chat_a_ = NewAmpChatPeerLinks(*harness_->runtime_a);
    recording_ = std::make_unique<RecordingChatPeerLinks>(*chat_a_);
    hops_ = std::make_unique<AmpCircuitHopRegistry>();
    circuit_r_ = std::make_unique<CircuitRelayServer>(*harness_->runtime_r);
    circuit_a_ = std::make_unique<CircuitClientCoordinator>(*harness_->runtime_a);
    circuit_r_->Start();
    circuit_r_->SetServeInbound(true);
    circuit_a_->Start();
  }

  void TearDown() override {
    if (circuit_a_) {
      circuit_a_->Stop();
    }
    if (circuit_r_) {
      circuit_r_->Stop();
    }
    circuit_a_.reset();
    circuit_r_.reset();
    hops_.reset();
    recording_.reset();
    chat_a_.reset();
    harness_.reset();
  }

  /** `runtime` dials `peer_key` and the bench runs until the link is up (or failed). */
  void Associate(pp::amp::AmpRuntime& runtime, const std::string& peer_key) {
    std::atomic<bool> done{false};
    std::optional<pp::amp::LinkRoe> result;
    runtime.EnsureAssociation(peer_key, [&](pp::amp::LinkRoe r) {
      result = std::move(r);
      done.store(true, std::memory_order_release);
    });
    harness_->PumpUntil([&done] { return done.load(std::memory_order_acquire); }, 2500);
    ASSERT_TRUE(done.load(std::memory_order_acquire)) << "no answer dialling " << peer_key;
    ASSERT_TRUE(static_cast<bool>(*result)) << result->error().message;
  }

  /** B holds its link to the relay (parked there); A has one to the relay under `hop_key`. */
  void WarmAnswererAndOfferer(const std::string& hop_key) {
    ASSERT_NO_FATAL_FAILURE(Associate(*harness_->runtime_b, "relay"));
    ASSERT_NO_FATAL_FAILURE(Associate(*harness_->runtime_a, hop_key));
  }

  /** A's reach through `links`, its turns on A's io lane and timers on the Amp clock. */
  std::unique_ptr<AmpCircuitHopReach> MakeReach(IChatPeerLinks& links, AmpCircuitHopReach::CollectRelays collect,
                                                AmpCircuitHopReach::TryPunchAsync punch) {
    auto reach = std::make_unique<AmpCircuitHopReach>(
        *circuit_a_, *hops_, links, std::move(collect), std::move(punch),
        AmpCircuitHopReach::TryPunchViaIntroducerAsync{},
        [rt = harness_->runtime_a](std::function<void()> task) { rt->PostToIo(std::move(task)); },
        [rt = harness_->runtime_a](std::chrono::milliseconds delay, std::function<void()> task) {
          (void)rt->PostAfter(delay, std::move(task));
        });
    reach->SetClock([clock = harness_->clock]() { return clock->NowMs(); });
    return reach;
  }

  static AmpCircuitHopReach::CollectRelays Relays(std::vector<std::string> keys) {
    return [keys = std::move(keys)](const std::string& exclude) {
      std::vector<std::string> out;
      for (const auto& key : keys) {
        if (key != exclude) {
          out.push_back(key);
        }
      }
      return out;
    };
  }

  std::unique_ptr<test::AmpMeshTripleHarness> harness_;
  std::unique_ptr<IChatPeerLinks> chat_a_;
  std::unique_ptr<RecordingChatPeerLinks> recording_;
  std::unique_ptr<AmpCircuitHopRegistry> hops_;
  std::unique_ptr<CircuitRelayServer> circuit_r_;
  std::unique_ptr<CircuitClientCoordinator> circuit_a_;
};

TEST_F(AmpCircuitHopReachPolicyTest, CallMediaEnsureSkipsEnsureAssociationAndPreferredMultiaddr) {
  WarmAnswererAndOfferer("relay");

  const std::string private_ma = "/ip4/10.255.255.1/udp/9/adp/2/p2p/" + harness_->peer_id_b;
  ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint(harness_->peer_id_b, private_ma)));
  ASSERT_TRUE(recording_->GetLinkSnapshot(harness_->peer_id_b).has_endpoint);
  ASSERT_FALSE(recording_->IsConnected(harness_->peer_id_b));

  recording_->ensure_association_calls = 0;
  recording_->preferred_multiaddr_calls = 0;
  recording_->nested_over_carrier_calls = 0;

  // Punch miss (expected under dual-NAT) — fall through to nested circuit.
  auto reach = MakeReach(*recording_, Relays({"relay"}), PunchMisses("punch burst dial timed out"));

  ReachWait ensure_wait;
  reach->TryEnsurePeerReachableAsync(harness_->peer_id_b, ensure_wait.Fn());
  ensure_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(ensure_wait.Ok()) << ensure_wait.Message();
  EXPECT_TRUE(recording_->IsConnected(harness_->peer_id_b));

  EXPECT_EQ(recording_->ensure_association_calls, 0)
      << "must not dial private punch MA before circuit (hard-w5 Phase-2)";
  EXPECT_NE(recording_->last_preferred_peer, harness_->peer_id_b)
      << "nested call-media must not PreferredMultiaddr the target (private punch MA poison)";
  EXPECT_GE(recording_->nested_over_carrier_calls, 1);
}

TEST_F(AmpCircuitHopReachPolicyTest, CallMediaEnsureSucceedsDespiteDialablePeerInDialBackoff) {
  // Dogfood two-net: peer has_endpoint (dialable) but ADP dial is in backoff. Product Ensure must
  // still reach Connected via nested circuit and must not call EnsureAssociation (hard-w5 Phase-2).
  WarmAnswererAndOfferer("relay");

  const std::string private_ma = "/ip4/10.255.255.9/udp/9/adp/2/p2p/" + harness_->peer_id_b;
  ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint(harness_->peer_id_b, private_ma)));
  ASSERT_TRUE(recording_->GetLinkSnapshot(harness_->peer_id_b).has_endpoint);
  ASSERT_FALSE(recording_->IsConnected(harness_->peer_id_b));

  // If EnsureAssociation were called, it would answer dial-in-backoff.
  BackoffChatPeerLinks backoff_links(*recording_);
  auto reach = MakeReach(backoff_links, Relays({"relay"}), PunchMisses("punch burst dial timed out"));

  ReachWait ensure_wait;
  reach->TryEnsurePeerReachableAsync(harness_->peer_id_b, ensure_wait.Fn());
  ensure_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(ensure_wait.Ok()) << ensure_wait.Message();
  EXPECT_TRUE(backoff_links.IsConnected(harness_->peer_id_b));
  EXPECT_EQ(backoff_links.ensure_backoff_calls, 0)
      << "call-media Ensure must not ADP-dial a dialable-but-backoff peer (prefer circuit)";
}

// A call on a direct link wants a relay beside it (standby / TX-only escalation). The plain
// reach is satisfied by the direct link; the relayed reach builds the nested circuit anyway.
TEST_F(AmpCircuitHopReachPolicyTest, RelayedReachBuildsACircuitBesideADirectLink) {
  WarmAnswererAndOfferer("relay");
  ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("b-direct", harness_->ma_b)));
  ASSERT_NO_FATAL_FAILURE(Associate(*harness_->runtime_a, "b-direct"));
  ASSERT_TRUE(recording_->IsConnected(harness_->peer_id_b));
  ASSERT_FALSE(recording_->IsConnectedRelayed(harness_->peer_id_b));

  auto reach = MakeReach(*recording_, Relays({"relay"}), PunchMisses("no punch here"));

  recording_->nested_over_carrier_calls = 0;
  ReachWait plain;
  reach->TryEnsurePeerReachableAsync(harness_->peer_id_b, plain.Fn());
  plain.PumpUntilDone(*harness_);
  ASSERT_TRUE(plain.Ok()) << plain.Message();
  EXPECT_EQ(recording_->nested_over_carrier_calls, 0) << "the direct link satisfies a plain reach";

  ReachWait relayed;
  reach->TryEnsureRelayedAsync(harness_->peer_id_b, relayed.Fn());
  relayed.PumpUntilDone(*harness_);
  ASSERT_TRUE(relayed.Ok()) << relayed.Message();
  EXPECT_GE(recording_->nested_over_carrier_calls, 1);
  EXPECT_TRUE(recording_->IsConnectedRelayed(harness_->peer_id_b)) << "a relay carrier beside the direct link";
  EXPECT_TRUE(harness_->runtime_a->ConnectedLinkFor("b-direct").has_value()) << "the direct link is untouched";
}

// HR005: a home node names the relay it parked on; a dialer whose own surface lacks that relay (no seeds of its own,
// or others) still walks it, since it can dial it. One it cannot dial is no relay to it.
TEST_F(AmpCircuitHopReachPolicyTest, ARelayThePeerNamesIsWalkedOffOurOwnSurface) {
  WarmAnswererAndOfferer("relay");
  auto reach = MakeReach(*recording_, Relays({}), PunchMisses("no punch here"));

  ReachWait undialable;
  reach->TryEnsurePeerReachableViaAsync(harness_->peer_id_b, undialable.Fn(), true, {"relay-nobody-knows"});
  undialable.PumpUntilDone(*harness_);
  EXPECT_FALSE(undialable.Ok());

  ReachWait named;
  reach->TryEnsurePeerReachableViaAsync(harness_->peer_id_b, named.Fn(), true, {"relay"});
  named.PumpUntilDone(*harness_);
  ASSERT_TRUE(named.Ok()) << named.Message();
  EXPECT_TRUE(recording_->IsConnectedRelayed(harness_->peer_id_b));
}

// docs/DHT.md § 8.4, Lower: the relay a reach ranks last in its band (the DHT helper that found the peer) is walked
// after the other relays of that band: here R under two keys, both connected, which the walk would try in turn.
TEST_F(AmpCircuitHopReachPolicyTest, ARelayRankedLastInItsBandIsWalkedAfterTheOthers) {
  WarmAnswererAndOfferer("relay");
  ASSERT_NO_FATAL_FAILURE(Associate(*harness_->runtime_a, harness_->peer_id_r));
  auto reach = MakeReach(*recording_, Relays({"relay", harness_->peer_id_r}), PunchMisses("no punch here"));

  ReachWait lower;
  reach->TryEnsurePeerReachableWithAsync(harness_->peer_id_b, lower.Fn(), true, CircuitReachHints{{}, "relay"});
  lower.PumpUntilDone(*harness_);
  ASSERT_TRUE(lower.Ok()) << lower.Message();
  ASSERT_FALSE(recording_->backoff_cleared.empty());
  EXPECT_EQ(recording_->backoff_cleared.front(), harness_->peer_id_r) << "the other relay first";
}

// ... and only moved: the only relay there is stays in the walk, and the peer is reached through it.
TEST_F(AmpCircuitHopReachPolicyTest, ARelayRankedLastIsStillWalkedWhenItIsTheOnlyOne) {
  WarmAnswererAndOfferer("relay");
  auto reach = MakeReach(*recording_, Relays({"relay"}), PunchMisses("no punch here"));

  ReachWait lower;
  reach->TryEnsureCircuitOnlyWithAsync(harness_->peer_id_b, lower.Fn(), CircuitReachHints{{}, "relay"});
  lower.PumpUntilDone(*harness_);
  ASSERT_TRUE(lower.Ok()) << lower.Message();
  EXPECT_TRUE(recording_->IsConnectedRelayed(harness_->peer_id_b));
  EXPECT_EQ(recording_->backoff_cleared, std::vector<std::string>{"relay"});
}

// ... but the walk still stops at its bridges (4) and its time (docs/DHT.md § 8.4): with four relays of its band
// before it, the relay ranked last gets no bridge in this reach, and if it was the one that would carry, the reach
// fails. Nothing is kept against it: the next reach, ranking nothing, bridges through it in its usual place.
TEST_F(AmpCircuitHopReachPolicyTest, ARelayRankedLastBehindTheWalksBridgesIsNotTriedButTheNextReachTriesIt) {
  WarmAnswererAndOfferer("relay");
  std::vector<std::string> relays{"relay"};
  for (int i = 1; i <= 4; ++i) { // relays nobody answers at: each costs a bridge, which times out
    const std::string key = "silent-relay-" + std::to_string(i);
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint(
        key, "/ip4/10.9.9." + std::to_string(i) + "/udp/1/adp/2/p2p/QmSilentRelay" + std::to_string(i))));
    relays.push_back(key);
  }
  auto reach = MakeReach(*recording_, Relays(relays), PunchMisses("no punch here"));

  ReachWait lower;
  reach->TryEnsureCircuitOnlyWithAsync(harness_->peer_id_b, lower.Fn(), CircuitReachHints{{}, "relay"});
  lower.PumpUntilDone(*harness_, 40'000); // two rounds of bridges that time out (4 s each, virtual)
  EXPECT_FALSE(lower.Ok()) << "the four silent relays spent the walk's bridges";
  EXPECT_EQ(recording_->backoff_cleared.size(), kCircuitMaxStartBridgeAttempts);
  EXPECT_EQ(std::count(recording_->backoff_cleared.begin(), recording_->backoff_cleared.end(), "relay"), 0)
      << "the relay ranked last got no bridge";
  EXPECT_FALSE(recording_->IsConnectedRelayed(harness_->peer_id_b));

  recording_->backoff_cleared.clear();
  // The bench's links idle out over that walk's 14 s: B parks at the relay again, A dials it again.
  ASSERT_NO_FATAL_FAILURE(WarmAnswererAndOfferer("relay"));
  ReachWait next;
  reach->TryEnsureCircuitOnlyWithAsync(harness_->peer_id_b, next.Fn(), CircuitReachHints{});
  next.PumpUntilDone(*harness_);
  ASSERT_TRUE(next.Ok()) << next.Message();
  ASSERT_FALSE(recording_->backoff_cleared.empty());
  EXPECT_EQ(recording_->backoff_cleared.front(), "relay") << "first again, as the walk ranks it";
  EXPECT_TRUE(recording_->IsConnectedRelayed(harness_->peer_id_b));
}

// Only a circuit's dialer records its hop. On the target's side (B, dialed through R) an upgrade asks the relays B is
// parked on — the peer could only have come through one of them — and moves on while one may help; with none it has
// nothing to upgrade (seen on two devices on one LAN: the answerer's upgrade failed before any punch left it).
TEST_F(AmpCircuitHopReachPolicyTest, TheTargetSideUpgradesThroughTheRelaysItIsParkedOn) {
  WarmAnswererAndOfferer("relay");
  auto reach_a = MakeReach(*recording_, Relays({"relay"}), PunchMisses("no punch here"));
  ReachWait relayed;
  reach_a->TryEnsureRelayedAsync(harness_->peer_id_b, relayed.Fn());
  relayed.PumpUntilDone(*harness_);
  ASSERT_TRUE(relayed.Ok()) << relayed.Message();

  auto chat_b = NewAmpChatPeerLinks(*harness_->runtime_b);
  ASSERT_TRUE(chat_b->IsConnectedRelayed(harness_->peer_id_a)) << "B holds the nested link A dialed";
  AmpCircuitHopRegistry hops_b; // B dialed nothing: no hop
  CircuitClientCoordinator circuit_b(*harness_->runtime_b);
  circuit_b.Start();
  std::vector<std::string> introducers;
  AmpCircuitHopReach reach_b(
      circuit_b, hops_b, *chat_b, Relays({"relay-not-parked", "relay"}), {},
      [&introducers](const std::string& introducer, const std::string&, PunchIntroducerWalk::Done on_done) {
        introducers.push_back(introducer);
        on_done(PunchIntroducerWalk::Failure::Of(PunchIntroducerWalk::Err::NoPath, "no punch here"));
      },
      [rt = harness_->runtime_b](std::function<void()> task) { rt->PostToIo(std::move(task)); });

  ReachWait unparked;
  harness_->runtime_b->PostToIo([&] { reach_b.TryUpgradeToDirectAsync(harness_->peer_id_a, unparked.Fn()); });
  unparked.PumpUntilDone(*harness_);
  EXPECT_EQ(unparked.Code(), CircuitReachErr::NoCircuit) << unparked.Message();
  EXPECT_TRUE(introducers.empty());

  std::atomic<bool> reserved{false};
  circuit_b.StartReserve("relay", [&reserved](CircuitClientCoordinator::BridgeRoe r) {
    EXPECT_TRUE(static_cast<bool>(r)) << r.error().message;
    reserved.store(true, std::memory_order_release);
  });
  harness_->PumpUntil([&reserved] { return reserved.load(std::memory_order_acquire); }, 2500);
  ASSERT_TRUE(circuit_b.HoldsReservation("relay"));

  ReachWait upgrade;
  harness_->runtime_b->PostToIo([&] { reach_b.TryUpgradeToDirectAsync(harness_->peer_id_a, upgrade.Fn()); });
  upgrade.PumpUntilDone(*harness_);
  EXPECT_EQ(upgrade.Code(), CircuitReachErr::PunchFailed) << upgrade.Message();
  EXPECT_EQ(introducers, std::vector<std::string>({"relay"})) << "only the relay B is parked on introduces";
  circuit_b.Stop();
}

// A key that is no PeerId and has no address (an account id a port was opened with) gets no bridge and no punch: the
// relays could not serve it, and the walk only cost them and the caller's timeout.
TEST_F(AmpCircuitHopReachPolicyTest, AKeyThatIsNoPeerIdIsNotBridgedOrPunched) {
  WarmAnswererAndOfferer("relay");
  int punches = 0;
  auto reach = MakeReach(*recording_, Relays({"relay"}),
                         [&punches](const std::string&, PeerReachRole, PunchIntroducerWalk::Done on_done) {
                           ++punches;
                           on_done(PunchIntroducerWalk::Failure::Of(PunchIntroducerWalk::Err::NoPath, "no"));
                         });
  ReachWait account;
  reach->TryEnsurePeerReachableAsync("account:not-a-peer-id", account.Fn());
  account.PumpUntilDone(*harness_);
  EXPECT_EQ(account.Code(), CircuitReachErr::BadRequest) << account.Message();
  ReachWait relayed;
  reach->TryEnsureRelayedAsync("account:not-a-peer-id", relayed.Fn());
  relayed.PumpUntilDone(*harness_);
  EXPECT_EQ(relayed.Code(), CircuitReachErr::BadRequest) << relayed.Message();
  EXPECT_EQ(recording_->nested_over_carrier_calls, 0);
  EXPECT_EQ(punches, 0);
}

TEST_F(AmpCircuitHopReachPolicyTest, CallMediaEnsureAcceptsHopPeerIdRelayKey) {
  WarmAnswererAndOfferer(harness_->peer_id_r);
  ASSERT_TRUE(recording_->GetLinkSnapshot(harness_->peer_id_r).has_endpoint);

  recording_->preferred_multiaddr_calls = 0;

  auto reach = MakeReach(*recording_, Relays({harness_->peer_id_r}), AmpCircuitHopReach::TryPunchAsync{});

  ReachWait ensure_wait;
  reach->TryEnsurePeerReachableAsync(harness_->peer_id_b, ensure_wait.Fn());
  ensure_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(ensure_wait.Ok()) << ensure_wait.Message();
  EXPECT_TRUE(recording_->IsConnected(harness_->peer_id_b));
  EXPECT_NE(recording_->last_preferred_peer, harness_->peer_id_b);
}

TEST_F(AmpCircuitHopReachPolicyTest, PrivateHopMaDoesNotPoisonPublicPreferred) {
  // Dogfood: CollectDialableCircuitRelayIds used to RegisterEndpoint directory private hop MAs
  // over a seed-warmed public Preferred → StartBridge sendto fail. Gate keeps public Preferred;
  // seed already has_endpoint so EnsureViaCircuit still dials the MemoryIo path (ma_r).
  WarmAnswererAndOfferer(harness_->peer_id_r);
  ASSERT_TRUE(recording_->GetLinkSnapshot(harness_->peer_id_r).has_endpoint);

  const std::string public_ma = "/ip4/203.0.113.50/udp/4001/adp/2/p2p/" + harness_->peer_id_r;
  const std::string private_hop_ma = "/ip4/10.255.255.7/udp/9/adp/2/p2p/" + harness_->peer_id_r;
  ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint(harness_->peer_id_r, public_ma)));
  ASSERT_EQ(recording_->PreferredMultiaddr(harness_->peer_id_r).value_or(""), public_ma);
  EXPECT_FALSE(CircuitHopDialBookAllowsRegister(private_hop_ma));
  EXPECT_TRUE(CircuitHopDialBookAllowsRegister(public_ma));

  // Same gate CircuitRendezvousCoordinator::DialableRelayIds uses.
  if (IsAdpMultiaddr(private_hop_ma) && CircuitHopDialBookAllowsRegister(private_hop_ma)) {
    (void)harness_->runtime_a->RegisterEndpoint(harness_->peer_id_r, private_hop_ma);
  }
  EXPECT_EQ(recording_->PreferredMultiaddr(harness_->peer_id_r).value_or(""), public_ma)
      << "private hop MA must not overwrite public PreferredMultiaddr";

  // Restore MemoryIo-dialable relay MA (public_ma is not on the harness fabric).
  ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint(harness_->peer_id_r, harness_->ma_r)));

  auto reach = MakeReach(*recording_, Relays({harness_->peer_id_r}), PunchMisses("punch burst dial timed out"));

  ReachWait ensure_wait;
  reach->TryEnsurePeerReachableAsync(harness_->peer_id_b, ensure_wait.Fn());
  ensure_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(ensure_wait.Ok()) << ensure_wait.Message();
  EXPECT_TRUE(recording_->IsConnected(harness_->peer_id_b));
}

TEST_F(AmpCircuitHopReachPolicyTest, SkipsWildcardPreferredRelayThenUsesDialable) {
  // Dogfood 084055: capability ingest left Preferred=/ip4/0.0.0.0 on seed; StartBridge sendto
  // then AV on next relay. Skip undialable Preferred and advance to a dialable hop.
  // Two relays of their own (no node on the bench) whose only address is a wildcard bind come
  // first, with no live link (a connected relay is bridged to by peer id whatever its Preferred
  // says, so the skip only guards a cold one); the dialable relay is cold too, and last.
  ASSERT_NO_FATAL_FAILURE(Associate(*harness_->runtime_b, "relay"));
  auto fresh_peer_id = []() -> std::string {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    EXPECT_TRUE(static_cast<bool>(keys));
    auto id = keys ? test::DeriveTestPeerId(keys->public_key) : pp::Roe<std::string>(Error("no keys"));
    EXPECT_TRUE(static_cast<bool>(id));
    return id ? *id : std::string();
  };
  const std::string wild4_key = fresh_peer_id();
  const std::string wild6_key = fresh_peer_id();
  ASSERT_FALSE(wild4_key.empty() || wild6_key.empty());
  const std::string wild4_ma = "/ip4/0.0.0.0/udp/53523/adp/2/p2p/" + wild4_key;
  const std::string wild6_ma = "/ip6/::/udp/53523/adp/2/p2p/" + wild6_key;
  ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint(wild4_key, wild4_ma)));
  ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint(wild6_key, wild6_ma)));
  std::vector<pp::amp::PeerLinkPhase> wild_phases_before;
  for (const auto& [key, ma] : {std::pair{wild4_key, wild4_ma}, std::pair{wild6_key, wild6_ma}}) {
    ASSERT_TRUE(recording_->GetLinkSnapshot(key).has_endpoint) << key;
    ASSERT_FALSE(recording_->IsConnected(key)) << key << " must have no live link";
    ASSERT_EQ(recording_->PreferredMultiaddr(key).value_or(""), ma);
    EXPECT_FALSE(CircuitHopMultiaddrIsUdpDialable(ma)) << ma;
    wild_phases_before.push_back(harness_->runtime_a->GetLinkSnapshot(key).phase);
  }

  // Alias "relay" keeps MemoryIo-dialable MA so StartBridge can succeed after skip.
  ASSERT_FALSE(recording_->IsConnected("relay"));
  ASSERT_TRUE(CircuitHopMultiaddrIsUdpDialable(recording_->PreferredMultiaddr("relay").value_or("")));

  auto reach =
      MakeReach(*recording_, Relays({wild4_key, wild6_key, "relay"}), PunchMisses("punch burst dial timed out"));

  ReachWait ensure_wait;
  reach->TryEnsurePeerReachableAsync(harness_->peer_id_b, ensure_wait.Fn());
  ensure_wait.PumpUntilDone(*harness_);
  // Which relays it dialled, checked before the answer (a dial to a wildcard one stalls the walk).
  EXPECT_EQ(reach->LastGoodRelayPeerKey(), "relay") << "the circuit went through the dialable relay";
  EXPECT_EQ(recording_->backoff_cleared, std::vector<std::string>{"relay"})
      << "a bridge was started through a relay whose Preferred is a wildcard bind";
  EXPECT_EQ(harness_->runtime_a->GetLinkSnapshot(wild4_key).phase, wild_phases_before[0])
      << "the /ip4/0.0.0.0 relay was dialled";
  EXPECT_EQ(harness_->runtime_a->GetLinkSnapshot(wild6_key).phase, wild_phases_before[1])
      << "the /ip6/:: relay was dialled";
  ASSERT_TRUE(ensure_wait.Ok()) << ensure_wait.Message();
  EXPECT_TRUE(recording_->IsConnected(harness_->peer_id_b));
}

TEST_F(AmpCircuitHopReachPolicyTest, CallMediaEnsureRunsCircuitBeforePunch) {
  // Dogfood 130521: punch∥circuit overlapped ADP OpenChannel after sendto-miss and AVd.
  // Circuit must run first; punch stays idle while nested circuit succeeds.
  WarmAnswererAndOfferer("relay");

  auto punch_started = std::make_shared<std::atomic<bool>>(false);
  auto hold_punch = std::make_shared<PunchIntroducerWalk::Done>();

  auto reach =
      MakeReach(*recording_, Relays({"relay"}),
                [punch_started, hold_punch](const std::string&, PeerReachRole, PunchIntroducerWalk::Done on_done) {
                  punch_started->store(true, std::memory_order_release);
                  *hold_punch = std::move(on_done);
                });

  ReachWait ensure_wait;
  reach->TryEnsurePeerReachableAsync(harness_->peer_id_b, ensure_wait.Fn());
  ensure_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(ensure_wait.Ok()) << ensure_wait.Message();
  EXPECT_TRUE(recording_->IsConnected(harness_->peer_id_b));
  EXPECT_FALSE(punch_started->load(std::memory_order_acquire))
      << "successful circuit must not start punch (no ADP overlap)";
  EXPECT_GE(recording_->nested_over_carrier_calls, 1);
  EXPECT_FALSE(hold_punch && *hold_punch);
}

TEST_F(AmpCircuitHopReachPolicyTest, AbortPendingSkipsPunchFallback) {
  // Leave / ConnectFailed must not fall through to punch after an aborted circuit miss.
  WarmAnswererAndOfferer("relay");

  auto punch_started = std::make_shared<std::atomic<bool>>(false);
  auto hold_punch = std::make_shared<PunchIntroducerWalk::Done>();

  // Intentionally no post_io: empty-relay miss + punch start must run synchronously so Abort
  // can win the race before any PostToIo turn. The empty relay list forces a circuit miss
  // without StartBridge, so Abort can win before any tunnel work.
  AmpCircuitHopReach reach(
      *circuit_a_, *hops_, *recording_, Relays({}),
      [punch_started, hold_punch](const std::string&, PeerReachRole, PunchIntroducerWalk::Done on_done) {
        punch_started->store(true, std::memory_order_release);
        *hold_punch = std::move(on_done);
      });

  ReachWait ensure_wait;
  reach.TryEnsurePeerReachableAsync(harness_->peer_id_b, ensure_wait.Fn());
  // Empty relay list fails circuit synchronously, then starts punch (held). Abort before punch
  // completion — finish must report aborted and must not treat punch as success.
  ASSERT_TRUE(punch_started->load(std::memory_order_acquire));
  ASSERT_TRUE(hold_punch && *hold_punch);
  reach.AbortPending();
  (*hold_punch)(PunchIntroducerWalk::WalkRoe());
  ASSERT_TRUE(ensure_wait.done.load(std::memory_order_acquire));
  ASSERT_FALSE(ensure_wait.Ok());
  EXPECT_EQ(ensure_wait.Code(), CircuitReachErr::Aborted) << ensure_wait.Message();
}

/**
 * L3.25 soft migration path (H002): punch epoch miss → circuit fallback. TryEnsureHopReachable runs punch first; on
 * window expiry / no dialable book entry, EnsureViaCircuit must still Install a media_relay hop.
 */
TEST_F(AmpCircuitHopReachPolicyTest, HopEnsureFallsThroughToCircuitAfterPunchWindowExpiry) {
  WarmAnswererAndOfferer("relay");

  ASSERT_FALSE(recording_->GetLinkSnapshot(harness_->peer_id_b).has_endpoint);
  ASSERT_FALSE(hops_->Find(harness_->peer_id_b, pp::amp::kAmpCircuitCarrierProtocolId).has_value());

  auto punch_calls = std::make_shared<int>(0);
  auto roles = std::make_shared<std::vector<PeerReachRole>>();
  auto reach = MakeReach(
      *recording_, Relays({"relay"}),
      [punch_calls, roles](const std::string&, PeerReachRole role, PunchIntroducerWalk::Done on_done) {
        ++(*punch_calls);
        roles->push_back(role);
        on_done(PunchIntroducerWalk::Failure::Of(PunchIntroducerWalk::Err::NoPath, "punch burst window expired"));
      });

  ReachWait ensure_wait;
  reach->TryEnsureHopReachableAsync(harness_->peer_id_b, ensure_wait.Fn());
  ensure_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(ensure_wait.Ok()) << ensure_wait.Message();
  EXPECT_EQ(*punch_calls, 1);
  // A hop is a third party by role: the audience does not hold its punch.
  EXPECT_EQ(*roles, std::vector<PeerReachRole>{PeerReachRole::ThirdParty});
  // A hop behind a circuit is reached by a link nested through it (its control channel and data lane open on
  // it); it was a tunnel of the media-relay protocol alone, with no lane.
  EXPECT_TRUE(hops_->Find(harness_->peer_id_b, pp::amp::kAmpCircuitCarrierProtocolId).has_value())
      << "circuit fallback must nest a link to the hop after punch window expiry";
  EXPECT_FALSE(hops_->Find(harness_->peer_id_b, kMediaRelayProtocolId).has_value());
  EXPECT_TRUE(recording_->IsConnectedRelayed(harness_->peer_id_b));
}

// A hop booked alone (an address booked behind, v16.37) has no address of its own: the hop is not taken as reachable
// by it, before the punch or after it, and the reach nests a link through the circuit.
TEST_F(AmpCircuitHopReachPolicyTest, AHopBookedAloneIsReachedThroughTheCircuit) {
  WarmAnswererAndOfferer("relay");
  pp::adp::IpEndpoint dead = harness_->addr_b;
  dead.port = static_cast<uint16_t>(dead.port + 1);
  ASSERT_TRUE(
      harness_->runtime_a->AppendEndpoint(harness_->peer_id_b, *pp::amp::FormatAdpMultiaddr(dead, harness_->peer_id_b))
          .valueOr(false));
  ASSERT_TRUE(recording_->GetLinkSnapshot(harness_->peer_id_b).has_endpoint);
  ASSERT_FALSE(recording_->GetLinkSnapshot(harness_->peer_id_b).has_own_endpoint);

  auto punch_calls = std::make_shared<int>(0);
  auto reach = MakeReach(*recording_, Relays({"relay"}),
                         [punch_calls](const std::string&, PeerReachRole, PunchIntroducerWalk::Done on_done) {
                           ++(*punch_calls);
                           on_done(PunchIntroducerWalk::Failure::Of(PunchIntroducerWalk::Err::NoPath, "no punch"));
                         });
  ReachWait ensure_wait;
  reach->TryEnsureHopReachableAsync(harness_->peer_id_b, ensure_wait.Fn());
  ensure_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(ensure_wait.Ok()) << ensure_wait.Message();
  EXPECT_EQ(*punch_calls, 1) << "not taken as reachable before the punch";
  EXPECT_TRUE(hops_->Find(harness_->peer_id_b, pp::amp::kAmpCircuitCarrierProtocolId).has_value())
      << "nor after it: nested through the circuit";
}

// The punch after a circuit miss goes toward the peer as its reach says (CircuitReachHints::role): a Peer by
// default, a ThirdParty when the reach is for one.
TEST_F(AmpCircuitHopReachPolicyTest, ThePunchAfterACircuitMissIsForWhomTheReachSays) {
  WarmAnswererAndOfferer("relay");
  auto roles = std::make_shared<std::vector<PeerReachRole>>();
  auto reach = MakeReach(*recording_, Relays({}),
                         [roles](const std::string&, PeerReachRole role, PunchIntroducerWalk::Done on_done) {
                           roles->push_back(role);
                           on_done(PunchIntroducerWalk::Failure::Of(PunchIntroducerWalk::Err::NoPath, "no"));
                         });

  ReachWait peer;
  reach->TryEnsurePeerReachableAsync(harness_->peer_id_b, peer.Fn());
  peer.PumpUntilDone(*harness_);
  CircuitReachHints third_party;
  third_party.role = PeerReachRole::ThirdParty;
  ReachWait service;
  reach->TryEnsurePeerReachableWithAsync(harness_->peer_id_b, service.Fn(), /*allow_circuit=*/true, third_party);
  service.PumpUntilDone(*harness_);

  EXPECT_FALSE(peer.Ok());
  EXPECT_FALSE(service.Ok());
  EXPECT_EQ(*roles, (std::vector<PeerReachRole>{PeerReachRole::Peer, PeerReachRole::ThirdParty}));
}

} // namespace
} // namespace pp::mesh
