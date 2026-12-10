// A call's paths moving: the call layer's tests of the mechanics — migration, and a relayed session under disturbance —
// on the live paths, and relay-only holding everywhere. A reaches B over a relay circuit (A↔R, R↔B, a nested link over
// the carrier); a direct A↔B link may join. On the mesh's VirtualClock harness (AmpMeshTripleHarness).
#include "mesh/live/LivePaths.h"

#include "amp/link/AmpRuntime.h"
#include "amp/testing/LinkFaults.h"
#include "mesh/live/LivePathMessages.h"
#include "mesh/live/LivePathPort.h"
#include "mesh/l4/circuit/CircuitRelayTypes.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"
#include "mesh/l4/circuit/client/AmpCircuitHopRegistry.h"
#include "mesh/l4/circuit/client/CircuitClientCoordinator.h"
#include "mesh/l4/circuit/serve/CircuitRelayServer.h"
#include "mesh/testing/live_paths_harness.h"
#include "mesh/testing/mesh_triple_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace pp::mesh {
namespace {

using namespace std::chrono_literals;
using test::LiveCallEnd;
using test::LiveTestFrame;

/** A done's result, read from the test thread. */
struct Result {
  std::atomic<bool> done{false};
  std::atomic<LivePathErr> err{LivePathErr::Ok};
  std::mutex mu;
  std::string message;
  LivePathDone Fn() {
    return [this](LivePathRoe r) {
      if (!r) {
        std::lock_guard lock(mu);
        message = r.error().message;
      }
      err = r ? LivePathErr::Ok : r.error().GetCode();
      done = true;
    };
  }
  bool ok() const { return done.load() && err.load() == LivePathErr::Ok; }
  std::string Message() {
    std::lock_guard lock(mu);
    return message;
  }
};

class LivePathCircuitTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    auto created = test::AmpMeshTripleHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
    harness_ = std::move(*created);
    // A↔R and R↔B only: A does not dial B directly.
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("relay", harness_->ma_r)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint("a", harness_->ma_a)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint("b", harness_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint(harness_->peer_id_b, harness_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_b->RegisterEndpoint("relay", harness_->ma_r)));
    harness_->runtime_a->EnableNestedCarrierAccept(true);
    harness_->runtime_b->EnableNestedCarrierAccept(true);
    hops_ = std::make_unique<AmpCircuitHopRegistry>();
    circuit_r_ = std::make_unique<CircuitRelayServer>(*harness_->runtime_r);
    circuit_a_ = std::make_unique<CircuitClientCoordinator>(*harness_->runtime_a);
    circuit_r_->Start();
    circuit_r_->SetServeInbound(true);
    circuit_a_->Start();
  }

  void TearDown() override {
    if (a_) {
      a_->Stop();
    }
    if (b_) {
      b_->Stop();
    }
    if (circuit_a_) {
      circuit_a_->Stop();
    }
    if (circuit_r_) {
      circuit_r_->Stop();
    }
    a_.reset();
    b_.reset();
    circuit_a_.reset();
    circuit_r_.reset();
    hops_.reset();
    harness_.reset();
  }

  /** The two ends' live paths (made on first use, with the options a test set before). */
  void MakeEnds() {
    if (a_) {
      return;
    }
    a_ = std::make_unique<LiveCallEnd>(*harness_->runtime_a, a_options_);
    b_port_ = std::make_shared<test::RecordingLivePathPort>(
        AmpLivePathPort(*harness_->runtime_b, test::WithTestProtocol(b_options_).protocol));
    b_ = std::make_unique<LiveCallEnd>(*harness_->runtime_b, b_port_, b_options_);
    a_->reconnect_window = reconnect_window_;
    b_->reconnect_window = reconnect_window_;
    ASSERT_TRUE(a_->Serve());
    ASSERT_TRUE(b_->Serve());
  }

  /** A → R → B: a bridge on the relay, then a nested link to B over it. */
  Roe<void> EstablishNestedPairPath() {
    CircuitBridgeTarget target;
    target.target_peer_id = harness_->peer_id_b;
    target.target_multiaddr = harness_->ma_b;
    target.target_protocol = pp::amp::kAmpCircuitCarrierProtocolId;
    std::atomic<bool> bridged{false};
    std::optional<CircuitClientCoordinator::BridgeRoe> bridge;
    auto tunnel_id = circuit_a_->StartBridge(
        "relay", target, {}, {},
        [&](CircuitClientCoordinator::BridgeRoe r) {
          bridge = std::move(r);
          bridged = true;
        },
        8000);
    if (!tunnel_id) {
      return Error("start bridge failed");
    }
    harness_->PumpUntil([&] { return bridged.load(); }, 2000);
    if (!bridge || !*bridge || !(*bridge)->session) {
      return Error("bridge failed");
    }
    std::atomic<bool> nested{false};
    bool nested_ok = false;
    harness_->runtime_a->EstablishNestedOverCarrier(harness_->peer_id_b, (*bridge)->session, true,
                                                    [&](pp::amp::LinkRoe r) {
                                                      nested_ok = static_cast<bool>(r);
                                                      nested = true;
                                                    });
    harness_->PumpUntil([&] { return nested.load(); }, 2000);
    if (!nested_ok || !harness_->runtime_a->IsConnected(harness_->peer_id_b)) {
      return Error("nested link not connected on A");
    }
    (void)hops_->Install(harness_->peer_id_b, "relay", pp::amp::kAmpCircuitCarrierProtocolId, (*bridge)->session,
                         tunnel_id);
    return {};
  }

  /** A relayed call A (offerer) → B, and (unless `with_direct` is false) a direct A↔B link beside it. */
  void LiveRelayedCallWithDirectLink(const bool with_direct = true, const LivePathSpec& spec = {}) {
    MakeEnds();
    auto nested = EstablishNestedPairPath();
    ASSERT_TRUE(nested) << nested.error().message;
    call_ = a_->Place(harness_->peer_id_b, tag_, /*offerer=*/true, spec);
    harness_->PumpUntil([&] { return call_.log->ready.load() && B() && B().log->ready.load(); }, 2500);
    ASSERT_TRUE(call_.log->ready.load()) << LivePathErrName(call_.log->open_err.load());
    ASSERT_TRUE(B() && B().log->ready.load());
    ASSERT_EQ(AKind(), PeerLinkKind::Relayed);
    if (with_direct) {
      ConnectDirectLink();
    }
  }

  /** The direct A↔B link ("b-direct" on A). */
  void ConnectDirectLink(const std::string& key = "b-direct") {
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint(key, harness_->ma_b)));
    std::atomic<bool> done{false};
    bool ok = false;
    harness_->runtime_a->EnsureAssociation(key, [&](pp::amp::LinkRoe r) {
      ok = static_cast<bool>(r);
      done = true;
    });
    harness_->PumpUntil([&] { return done.load(); }, 2000);
    ASSERT_TRUE(ok);
    const auto direct = harness_->runtime_a->SnapshotByDialKey(key);
    ASSERT_TRUE(direct.handle.valid());
    ASSERT_FALSE(direct.base.carrier_backed);
    direct_link_ = direct.handle;
  }

  LiveCallEnd::Call B() {
    return b_ ? b_->Get(tag_) : LiveCallEnd::Call{nullptr, std::make_shared<test::LiveCallLog>()};
  }
  LivePathState AState() { return call_.set->State(); }
  LivePathState BState() { return B() ? B().set->State() : LivePathState{}; }
  PeerLinkKind AKind() { return AState().active_kind; }
  PeerLinkKind BKind() { return BState().active_kind; }

  /** One frame each way, as a live call sends (A's must go while it has a path). */
  void SendNext() {
    const auto sent = call_.set->Send(LiveTestFrame(0, ++seq_));
    if (!AState().reconnecting) {
      ASSERT_TRUE(static_cast<bool>(sent)) << sent.error().message;
    }
    if (auto b = B()) {
      (void)b.set->Send(LiveTestFrame(0, seq_, {0x33}));
    }
  }

  /** Pumps until `done` while `budget` of virtual time passes, 5 ms a round (every path timer runs on that clock). */
  bool PumpVirtualUntil(const std::function<bool()>& done, const std::chrono::milliseconds budget) {
    constexpr int64_t kRoundMs = 5;
    for (int64_t passed = 0; !done() && passed < budget.count(); passed += kRoundMs) {
      harness_->PumpAll(); // advances the clock 1 ms
      harness_->clock->Advance(kRoundMs - 1);
    }
    return done();
  }

  /** Sends while pumping until `done` (rounds, not time): a migration's handshake at network pace. */
  bool SendUntil(const std::function<bool()>& done, const int rounds = 400) {
    for (int i = 0; i < rounds && !done(); ++i) {
      SendNext();
      harness_->PumpAll();
    }
    return done();
  }

  /** The call under way a moment: each end has heard the other's heartbeats (silence then means a dead path). */
  void HearEachOther() {
    PumpVirtualUntil([] { return false; }, std::chrono::milliseconds(2 * kLivePathActiveHeartbeatMs));
  }

  size_t BFrames() { return B().log->Frames(); }

  /** Frames from A reach B again (after a switch or a failover). */
  void ExpectMediaFlows(const char* what) {
    const size_t before = BFrames();
    SendNext();
    harness_->PumpUntil([&] { return BFrames() > before; }, 2000);
    EXPECT_GT(BFrames(), before) << what;
  }

  /**
   * B's mux sends A a CLOSE for its media channel on the direct link, behind B's paths' back (no bye follows): the
   * channel B's port handed over with class Realtime on its direct link to A, closed from below (Amp's LinkFaults).
   */
  bool InjectMediaCloseFromB() {
    const auto direct = harness_->runtime_b->SnapshotByPeerId(harness_->peer_id_a, pp::amp::TransportClass::Adp);
    if (!direct.handle.valid() || direct.base.carrier_backed) {
      return false;
    }
    for (const auto& seen : b_port_->Channels()) {
      if (seen.link != direct.handle || seen.cls != pp::amp::ChannelClass::Realtime) {
        continue;
      }
      const auto state = harness_->runtime_b->GetChannelState(seen.link, seen.channel_id);
      if (state == pp::amp::ChannelState::Open) {
        return static_cast<bool>(
            pp::amp::testing::CloseChannelFromBelow(*harness_->runtime_b, seen.link, seen.channel_id));
      }
    }
    return false;
  }

  /** The call moved relayed → direct, the relay kept as both ends' standby. */
  void OnDirectWithRelayStandby() {
    LiveRelayedCallWithDirectLink();
    Result moved;
    call_.set->MigrateTo(direct_link_, moved.Fn());
    ASSERT_TRUE(PumpVirtualUntil(
        [&] {
          SendNext();
          return moved.ok() && AState().standby && BState().standby;
        },
        4s))
        << moved.Message();
    ASSERT_EQ(AKind(), PeerLinkKind::Direct);
    ASSERT_EQ(BKind(), PeerLinkKind::Direct);
  }

  std::unique_ptr<test::AmpMeshTripleHarness> harness_;
  std::unique_ptr<AmpCircuitHopRegistry> hops_;
  std::unique_ptr<CircuitRelayServer> circuit_r_;
  std::unique_ptr<CircuitClientCoordinator> circuit_a_;
  LivePaths::Options a_options_;
  LivePaths::Options b_options_;
  std::chrono::milliseconds reconnect_window_{kLivePathReconnectWindowMs};
  std::unique_ptr<LiveCallEnd> a_;
  std::unique_ptr<LiveCallEnd> b_;
  /** B's port, recording the channels it hands over (InjectMediaCloseFromB). */
  std::shared_ptr<test::RecordingLivePathPort> b_port_;
  const std::string tag_ = "call-migrate";
  LiveCallEnd::Call call_;
  pp::amp::LinkHandle direct_link_{};
  uint32_t seq_ = 0;
};

// ---- migration
// -------------------------------------------------------------------------------------------------------

using LivePathMigrationTest = LivePathCircuitTest;

// Make-before-break: the call moves from the relay to a direct link while frames keep flowing — every frame once,
// in order — then the relay path is released and may go silent without touching the call.
TEST_F(LivePathMigrationTest, RelayedSessionMovesToDirectWithoutLosingAFrame) {
  LiveRelayedCallWithDirectLink();
  for (int i = 0; i < 5; ++i) {
    SendNext();
    harness_->PumpAll();
  }
  Result migrated;
  call_.set->MigrateTo(direct_link_, migrated.Fn());
  ASSERT_TRUE(SendUntil([&] { return migrated.done.load() && B().log->path.load() == PeerLinkKind::Direct; }));
  ASSERT_TRUE(migrated.ok()) << migrated.Message();
  for (int i = 0; i < 20; ++i) {
    SendNext();
    harness_->PumpAll();
  }
  harness_->PumpUntil([&] { return BFrames() >= seq_; }, 2000);
  EXPECT_EQ(AKind(), PeerLinkKind::Direct);
  EXPECT_EQ(BKind(), PeerLinkKind::Direct);
  EXPECT_EQ(call_.log->path.load(), PeerLinkKind::Direct);
  EXPECT_EQ(AState().active_gen, 1u);
  EXPECT_EQ(call_.log->path_gen.load(), 1u) << "the event says the generation";
  std::vector<uint32_t> expected(seq_);
  for (uint32_t i = 0; i < seq_; ++i) {
    expected[i] = i + 1;
  }
  EXPECT_EQ(B().log->Seqs(), expected) << "every frame once, in order, across the switch";
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return !AState().retiring && !BState().retiring;
      },
      4s))
      << "old path released";
  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 40; ++i) {
    harness_->clock->Advance(250);
    SendNext();
    harness_->PumpAll();
  }
  EXPECT_EQ(AState().phase, LivePathState::Phase::Ready);
  EXPECT_EQ(BState().phase, LivePathState::Phase::Ready);
  ExpectMediaFlows("frames flow on the direct path");
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// The direct link dies mid-call; both ends switch to the warm relay standby at once.
TEST_F(LivePathMigrationTest, LostDirectLinkFailsOverToTheRelayStandby) {
  OnDirectWithRelayStandby();
  ASSERT_GT(harness_->runtime_a->RequestDropLink("b-direct"), 0u);
  SendUntil([&] { return AKind() == PeerLinkKind::Relayed && BKind() == PeerLinkKind::Relayed; });
  EXPECT_EQ(AKind(), PeerLinkKind::Relayed);
  EXPECT_EQ(BKind(), PeerLinkKind::Relayed);
  EXPECT_EQ(call_.log->path.load(), PeerLinkKind::Relayed);
  EXPECT_EQ(B().log->path.load(), PeerLinkKind::Relayed);
  const size_t before = BFrames();
  for (int i = 0; i < 10; ++i) {
    SendNext();
    harness_->PumpAll();
  }
  harness_->PumpUntil([&] { return BFrames() >= before + 10; }, 2000);
  EXPECT_GE(BFrames(), before + 10) << "every frame after the switch arrives";
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// The direct path goes quiet while its link stays up: after 1.5 s without heartbeat or media both ends move.
TEST_F(LivePathMigrationTest, SilentDirectPathFailsOverToTheRelayStandby) {
  OnDirectWithRelayStandby();
  b_->paths->SetSilencedKindForTest(PeerLinkKind::Direct);
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() == PeerLinkKind::Relayed && BKind() == PeerLinkKind::Relayed;
      },
      5s))
      << "both ends fail over";
  b_->paths->SetSilencedKindForTest(PeerLinkKind::Unknown);
  ExpectMediaFlows("frames flow on the relay");
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// The peer's media CLOSE (best effort) can overtake its bye. While the path waits for the control channel's word,
// silence switches nothing and frames drop quietly; with no word by the wait's end the path is lost — onto the standby.
TEST_F(LivePathMigrationTest, AMediaCloseAheadOfTheByeHoldsThePathForTheWait) {
  OnDirectWithRelayStandby();
  b_->paths->SetSilencedKindForTest(PeerLinkKind::Direct);
  (void)PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      600ms);
  ASSERT_EQ(AKind(), PeerLinkKind::Direct) << "not silent long enough to fail over yet";
  ASSERT_TRUE(InjectMediaCloseFromB());
  EXPECT_FALSE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() != PeerLinkKind::Direct;
      },
      std::chrono::milliseconds(kLivePathByeAwaitMs - 100)));
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() == PeerLinkKind::Relayed;
      },
      1000ms))
      << "no word: a lost path, onto the standby";
  EXPECT_EQ(call_.log->gone.load(), 0);
  EXPECT_EQ(call_.log->byes.load(), 0);
}

// A muted peer still heartbeats and sends silence frames — a quiet mic never trips failover.
TEST_F(LivePathMigrationTest, QuietButAliveDirectPathStays) {
  OnDirectWithRelayStandby();
  EXPECT_FALSE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() != PeerLinkKind::Direct || BKind() != PeerLinkKind::Direct;
      },
      2500ms));
}

// The call's only path (the relay) dies and the peer has no other link. Both ends keep the set (reconnecting)
// and say so, until the offerer moves it onto a new direct link.
TEST_F(LivePathMigrationTest, SessionWithNoPathLeftReconnectsOntoANewLink) {
  LiveRelayedCallWithDirectLink(/*with_direct=*/false);
  HearEachOther();
  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 60 && !(AState().reconnecting && BState().reconnecting); ++i) {
    harness_->clock->Advance(250);
    harness_->PumpAll();
  }
  ASSERT_TRUE(AState().reconnecting) << "the relay is gone: no path left";
  ASSERT_TRUE(BState().reconnecting);
  EXPECT_EQ(AState().phase, LivePathState::Phase::Ready) << "kept for the reconnect window";
  harness_->PumpUntil([&] { return call_.log->lost.load() > 0 && B().log->lost.load() > 0; }, 1000);
  EXPECT_EQ(call_.log->lost.load(), 1) << "no other link: the loss is reported at once";
  EXPECT_EQ(B().log->lost.load(), 1);

  ConnectDirectLink();
  Result moved;
  call_.set->MigrateTo(LivePathSpec{}, 2s, moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return moved.done.load() && !BState().reconnecting; }));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  EXPECT_FALSE(AState().reconnecting);
  EXPECT_FALSE(BState().reconnecting);
  EXPECT_EQ(AKind(), PeerLinkKind::Direct);
  EXPECT_EQ(BKind(), PeerLinkKind::Direct);
  (void)PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      1500ms); // past the release
  EXPECT_FALSE(AState().standby) << "the lost path left no channel-less standby behind";
  EXPECT_FALSE(BState().standby);
  ExpectMediaFlows("frames flow again");
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// No new path within the reconnect window → the set is gone (a dropped call, never a clean end).
TEST_F(LivePathMigrationTest, NoNewPathWithinTheWindowFailsTheSession) {
  reconnect_window_ = 300ms;
  LiveRelayedCallWithDirectLink(/*with_direct=*/false);
  HearEachOther();
  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 60 && !AState().reconnecting; ++i) {
    harness_->clock->Advance(250);
    harness_->PumpAll();
  }
  ASSERT_TRUE(AState().reconnecting);
  EXPECT_TRUE(PumpVirtualUntil([&] { return call_.log->gone.load() > 0 && B().log->gone.load() > 0; }, 3s));
  EXPECT_EQ(call_.log->gone_why.load(), LivePathsGone::ReconnectWindow);
  EXPECT_EQ(B().log->gone_why.load(), LivePathsGone::ReconnectWindow);
  EXPECT_EQ(AState().phase, LivePathState::Phase::Closed);
  EXPECT_EQ(call_.log->byes.load() + B().log->byes.load(), 0);
}

// A close with bye says it on the active path ahead of the channels' close: the peer's call hears its word (and
// ends) — no lost path, no reconnect window.
TEST_F(LivePathMigrationTest, AHangUpSaysByeAndThePeersLinkEndsCleanly) {
  LiveRelayedCallWithDirectLink(/*with_direct=*/false);
  for (int i = 0; i < 5; ++i) {
    SendNext();
    harness_->PumpAll();
  }
  auto b = B();
  call_.set->Close(/*say_bye=*/true);
  harness_->PumpUntil([&] { return b.set->State().phase == LivePathState::Phase::Closed; }, 2000);
  EXPECT_EQ(b.set->State().phase, LivePathState::Phase::Closed) << "the peer's set is gone at once";
  EXPECT_EQ(b.log->byes.load(), 1) << "the bye came up as the call's word";
  EXPECT_EQ(b.log->gone.load(), 0);
  EXPECT_EQ(b.log->lost.load(), 0);
  EXPECT_EQ(call_.log->gone.load(), 0) << "our own close reports nothing";
}

// One end lost the path (its peer went quiet) and closed it. That close, with no bye, is a lost path at the other
// end too: both keep the set, and the offerer's move onto a new link brings it back.
TEST_F(LivePathMigrationTest, APathClosedWithoutByeIsLostAtBothEndsAndTheSessionComesBack) {
  LiveRelayedCallWithDirectLink(/*with_direct=*/false);
  (void)PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      700ms);
  a_->paths->SetSilencedKindForTest(PeerLinkKind::Relayed);
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AState().reconnecting && BState().reconnecting;
      },
      8s))
      << "B lost the path to the silence and closed it; A took that close as a lost path";
  harness_->PumpUntil([&] { return call_.log->lost.load() > 0 && B().log->lost.load() > 0; }, 1000);
  EXPECT_EQ(call_.log->lost.load(), 1);
  EXPECT_EQ(B().log->lost.load(), 1);
  EXPECT_EQ(call_.log->gone.load(), 0) << "a bare peer_close is no hang-up";
  EXPECT_EQ(AState().phase, LivePathState::Phase::Ready) << "kept for the reconnect window";

  a_->paths->SetSilencedKindForTest(PeerLinkKind::Unknown);
  ConnectDirectLink();
  Result moved;
  call_.set->MigrateTo(LivePathSpec{}, 2s, moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return moved.done.load() && !BState().reconnecting; }));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  EXPECT_FALSE(AState().reconnecting);
  EXPECT_FALSE(BState().reconnecting);
  ExpectMediaFlows("frames flow again");
}

// The call's link dies while the peer is still connected on another one (a dual-dial election dropped the link the
// call had bound). The offerer moves the set there at once and neither end reports a loss.
TEST_F(LivePathMigrationTest, LostLinkWithAnotherLinkToThePeerRebindsQuietly) {
  LiveRelayedCallWithDirectLink();
  HearEachOther();
  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 60 && AKind() == PeerLinkKind::Relayed && BKind() == PeerLinkKind::Relayed; ++i) {
    harness_->clock->Advance(250);
    SendNext();
    harness_->PumpAll();
  }
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() == PeerLinkKind::Direct && BKind() == PeerLinkKind::Direct && !AState().reconnecting &&
               !BState().reconnecting;
      },
      3s))
      << "both ends on the surviving direct link";
  PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      std::chrono::milliseconds(kLivePathQuietRebindGraceMs + 300));
  EXPECT_EQ(call_.log->lost.load(), 0);
  EXPECT_EQ(B().log->lost.load(), 0);
  EXPECT_FALSE(AState().standby) << "the dead relay leaves no standby behind";
  EXPECT_FALSE(BState().standby);
  EXPECT_EQ(call_.log->path.load(), PeerLinkKind::Direct);
  EXPECT_EQ(B().log->path.load(), PeerLinkKind::Direct);
  ExpectMediaFlows("frames flow on the direct link");
}

// A second path joins as the warm standby (`path_add`) while TX stays; losing the active path fails over.
TEST_F(LivePathMigrationTest, AddedStandbyKeepsTheSessionWhereItIsAndTakesOverOnLoss) {
  LiveRelayedCallWithDirectLink();
  Result added;
  call_.set->AddStandby(LivePathSpec{}, 2s, added.Fn());
  ASSERT_TRUE(SendUntil([&] { return added.done.load() && BState().standby; }));
  ASSERT_TRUE(added.ok()) << added.Message();
  EXPECT_EQ(AKind(), PeerLinkKind::Relayed) << "TX did not move";
  EXPECT_EQ(BKind(), PeerLinkKind::Relayed);
  EXPECT_EQ(AState().standby_kind, PeerLinkKind::Direct);
  EXPECT_EQ(BState().standby_kind, PeerLinkKind::Direct);
  EXPECT_EQ(call_.log->path_changes.load(), 0) << "no path change reported";
  harness_->PumpUntil([&] { return BFrames() >= seq_; }, 2000);
  std::vector<uint32_t> expected(seq_);
  for (uint32_t i = 0; i < seq_; ++i) {
    expected[i] = i + 1;
  }
  EXPECT_EQ(B().log->Seqs(), expected) << "every frame once, in order";

  Result second;
  call_.set->AddStandby(LivePathSpec{}, 2s, second.Fn());
  harness_->PumpUntil([&] { return second.done.load(); }, 500);
  EXPECT_EQ(second.err.load(), LivePathErr::StandbyPresent) << "one standby per set";

  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 60 && !(AKind() == PeerLinkKind::Direct && BKind() == PeerLinkKind::Direct); ++i) {
    harness_->clock->Advance(250);
    SendNext();
    harness_->PumpAll();
  }
  EXPECT_EQ(AKind(), PeerLinkKind::Direct);
  EXPECT_EQ(BKind(), PeerLinkKind::Direct);
  EXPECT_EQ(call_.log->lost.load(), 0) << "a failover, not a reconnect";
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// A standby carries nothing until a failover, so the call's own control channel keeps its link hot — at both
// ends — and only while the set holds it.
TEST_F(LivePathMigrationTest, AStandbyKeepsItsLinkHotOnlyWhileTheSessionHoldsIt) {
  LiveRelayedCallWithDirectLink();
  harness_->runtime_a->MarkWarm("b-direct"); // chat to the same peer
  Result added;
  call_.set->AddStandby(direct_link_, added.Fn());
  ASSERT_TRUE(SendUntil([&] { return added.done.load() && BState().standby; }));
  ASSERT_TRUE(added.ok()) << added.Message();
  const auto tiers = [&] {
    std::pair<pp::amp::KeepaliveTier, pp::amp::KeepaliveTier> out{};
    if (const auto a = harness_->runtime_a->SnapshotOf(direct_link_)) {
      out.first = a->keepalive_tier;
    }
    if (const auto b = harness_->runtime_b->SnapshotByPeerId(harness_->peer_id_a);
        b.handle.valid() && !b.base.carrier_backed) {
      out.second = b.keepalive_tier;
    }
    return out;
  };
  EXPECT_EQ(tiers().first, pp::amp::KeepaliveTier::Hot) << "the standby keeps the link hot";
  EXPECT_EQ(tiers().second, pp::amp::KeepaliveTier::Hot) << "at the far end too";
  call_.set->Close(false);
  for (int i = 0; i < 50; ++i) {
    harness_->PumpAll();
  }
  EXPECT_EQ(tiers().first, pp::amp::KeepaliveTier::Warm) << "the call is over: chat's warm mark, not hot";
  EXPECT_EQ(tiers().second, pp::amp::KeepaliveTier::None) << "the far end held it for the call only";
}

// Amp v9 keeps no order across a link's channels: a peer that let its standby go and at once added a fresh one on the
// same link may have its `path_add` read before the old standby's close. The fresh channels replace the old ones —
// the add is not refused as "standby present".
TEST_F(LivePathMigrationTest, AFreshPathAddOnTheStandbysLinkReplacesItsOldChannels) {
  LiveRelayedCallWithDirectLink();
  Result added;
  call_.set->AddStandby(direct_link_, added.Fn());
  ASSERT_TRUE(SendUntil([&] { return added.done.load() && BState().standby; }));
  ASSERT_TRUE(added.ok()) << added.Message();
  // As A would send it, on a fresh control channel on the same link, while B still holds the old standby.
  std::optional<pp::amp::ChannelRoe> opened;
  const pp::amp::ChannelPolicy control = pp::amp::CallMediaControlChannelPolicy();
  harness_->runtime_a->OpenChannel(direct_link_, test::kLiveTestProtocolId, control,
                                   [&](pp::amp::ChannelRoe r) { opened = r; });
  ASSERT_TRUE(SendUntil([&] {
    return opened.has_value() &&
           harness_->runtime_a->GetChannelState(direct_link_, opened->value()) == pp::amp::ChannelState::Open;
  }));
  std::vector<std::string> replies;
  auto fresh =
      harness_->runtime_a->BindChannel(direct_link_, opened->value(), control, [&](pp::Roe<std::vector<uint8_t>> body) {
        if (body) {
          replies.emplace_back(body->begin(), body->end());
        }
        return true;
      });
  ASSERT_NE(fresh, nullptr);
  const std::string add = EncodeLivePathMigrate(tag_, 1, BState().active_gen + 1, /*standby_only=*/true);
  ASSERT_TRUE(fresh->Send(std::vector<uint8_t>(add.begin(), add.end())).isOk());
  ASSERT_TRUE(SendUntil([&] { return !replies.empty(); }));
  const auto ack = DecodeLivePathMessage(replies.front());
  ASSERT_TRUE(ack.has_value());
  EXPECT_TRUE(ack->ok) << replies.front();
}

// A `path_add` the peer never answers: the add times out and the set is unharmed.
TEST_F(LivePathMigrationTest, AnUnansweredStandbyAddLeavesTheSessionWithoutAStandby) {
  a_options_.limits.migrate_timeout = 300ms;
  LiveRelayedCallWithDirectLink();
  b_->paths->SetIgnorePathRequestsForTest(true);
  Result added;
  call_.set->AddStandby(direct_link_, added.Fn());
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return added.done.load();
      },
      3s));
  EXPECT_EQ(added.err.load(), LivePathErr::Timeout);
  EXPECT_FALSE(AState().standby);
  EXPECT_EQ(AKind(), PeerLinkKind::Relayed);
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// The link a call just moved onto dies while the path it left is still retiring: both ends go back onto that one.
TEST_F(LivePathMigrationTest, NewPathDyingBeforeTheReleaseFallsBackToThePathItLeft) {
  LiveRelayedCallWithDirectLink();
  Result moved;
  call_.set->MigrateTo(direct_link_, moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return moved.done.load() && BKind() == PeerLinkKind::Direct; }));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  ASSERT_TRUE(AState().retiring) << "the relay path is still draining";
  ASSERT_GT(harness_->runtime_a->RequestDropLink("b-direct"), 0u);
  SendUntil([&] { return AKind() == PeerLinkKind::Relayed && BKind() == PeerLinkKind::Relayed; });
  EXPECT_EQ(AKind(), PeerLinkKind::Relayed);
  EXPECT_EQ(BKind(), PeerLinkKind::Relayed);
  EXPECT_FALSE(AState().reconnecting);
  EXPECT_FALSE(BState().reconnecting);
  EXPECT_EQ(call_.log->path.load(), PeerLinkKind::Relayed);
  ExpectMediaFlows("frames flow on the relay again");
  PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      std::chrono::milliseconds(kLivePathQuietRebindGraceMs + 300));
  EXPECT_EQ(call_.log->lost.load(), 0);
  EXPECT_EQ(B().log->lost.load(), 0);
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// ... and with another direct link to the peer up (the election's winner), the driver moves onto it at once — not after
// the auto-upgrade backoff, by which time an unused cold link is dead.
TEST_F(LivePathMigrationTest, AfterFallingBackTheSessionTakesTheSurvivingDirectLinkAtOnce) {
  LiveRelayedCallWithDirectLink();
  call_.set->SetAutoUpgrade(true); // the paths' own move arms its 10 s backoff
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() == PeerLinkKind::Direct && BKind() == PeerLinkKind::Direct;
      },
      3s));
  ASSERT_TRUE(AState().retiring) << "the relay path is still draining";
  ASSERT_GT(harness_->runtime_a->RequestDropLink("b-direct"), 0u);
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() == PeerLinkKind::Relayed;
      },
      2s));
  ConnectDirectLink("b-direct-2");
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() == PeerLinkKind::Direct && BKind() == PeerLinkKind::Direct;
      },
      3s))
      << "on the surviving direct link well inside the 10 s backoff";
  EXPECT_EQ(call_.log->lost.load(), 0);
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// The candidate link is lost mid-migration: the driver may take the winning direct link at once.
TEST_F(LivePathMigrationTest, LostCandidateLinkDoesNotHoldBackTheNextDirectLink) {
  LiveRelayedCallWithDirectLink();
  b_->paths->SetIgnorePathRequestsForTest(true); // keep the first migration in flight
  call_.set->SetAutoUpgrade(true);
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AState().candidate;
      },
      2s));
  ASSERT_GT(harness_->runtime_a->RequestDropLink("b-direct"), 0u);
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return !AState().candidate;
      },
      2s))
      << "abandoned: candidate link lost";
  b_->paths->SetIgnorePathRequestsForTest(false);
  ConnectDirectLink("b-direct-2");
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() == PeerLinkKind::Direct && BKind() == PeerLinkKind::Direct;
      },
      3s))
      << "well inside the 10 s backoff";
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// A candidate that goes away mid-migration is abandoned: the set stays on its path, unharmed, at both ends.
TEST_F(LivePathMigrationTest, LostCandidateLeavesTheSessionOnItsPath) {
  LiveRelayedCallWithDirectLink();
  Result moved;
  call_.set->MigrateTo(direct_link_, moved.Fn());
  ASSERT_GT(harness_->runtime_a->RequestDropLink("b-direct"), 0u);
  ASSERT_TRUE(SendUntil([&] { return moved.done.load(); }));
  EXPECT_FALSE(moved.ok()) << "the migration did not complete";
  EXPECT_EQ(AKind(), PeerLinkKind::Relayed);
  EXPECT_EQ(AState().phase, LivePathState::Phase::Ready);
  EXPECT_EQ(BState().phase, LivePathState::Phase::Ready);
  EXPECT_FALSE(AState().candidate);
  harness_->PumpUntil([&] { return !BState().candidate; }, 500);
  EXPECT_FALSE(BState().candidate) << "the peer dropped its half too";
  ExpectMediaFlows("frames still flow on the relay");
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// A `migrate` the peer never answers: the driver gives up at its timeout and the set stays on its path.
TEST_F(LivePathMigrationTest, AnUnansweredMigrateLeavesTheSessionOnItsPath) {
  a_options_.limits.migrate_timeout = 200ms;
  LiveRelayedCallWithDirectLink();
  b_->paths->SetIgnorePathRequestsForTest(true);
  Result moved;
  call_.set->MigrateTo(direct_link_, moved.Fn());
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return moved.done.load();
      },
      3s));
  ASSERT_FALSE(moved.ok());
  EXPECT_EQ(moved.err.load(), LivePathErr::Timeout);
  EXPECT_NE(moved.Message().find("timed out"), std::string::npos) << moved.Message();
  EXPECT_EQ(AKind(), PeerLinkKind::Relayed);
  EXPECT_EQ(AState().phase, LivePathState::Phase::Ready);
  EXPECT_EQ(BState().phase, LivePathState::Phase::Ready);
}

// Either end may migrate (the answerer can be the one that notices the path is bad).
TEST_F(LivePathMigrationTest, TheAnswererMayMigrateToo) {
  LiveRelayedCallWithDirectLink();
  Result moved;
  B().set->MigrateTo(LivePathSpec{}, 2s, moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return moved.done.load() && AKind() == PeerLinkKind::Direct; }));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  EXPECT_EQ(AKind(), PeerLinkKind::Direct);
  EXPECT_EQ(BKind(), PeerLinkKind::Direct);
}

// Both ends start a migration at once: the glare winner's (the offerer's) goes ahead; the other yields and answers it.
TEST_F(LivePathMigrationTest, SimultaneousMigrationsTheOffererWins) {
  LiveRelayedCallWithDirectLink();
  Result a_moved;
  Result b_moved;
  call_.set->MigrateTo(direct_link_, a_moved.Fn());
  B().set->MigrateTo(LivePathSpec{}, 2s, b_moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return a_moved.done.load() && b_moved.done.load(); }));
  EXPECT_TRUE(a_moved.ok()) << a_moved.Message();
  EXPECT_FALSE(b_moved.ok()) << "the answerer's own attempt yields";
  harness_->PumpUntil([&] { return BKind() == PeerLinkKind::Direct; }, 500);
  EXPECT_EQ(AKind(), PeerLinkKind::Direct);
  EXPECT_EQ(BKind(), PeerLinkKind::Direct);
  EXPECT_EQ(AState().active_gen, 1u) << "moved exactly once";
}

// An offerer that joined the answerer's hello still wins the glare (the paths' half): the role the caller gives — not
// the PeerId order — decides the glare. The offerer is made the PeerId loser here; it still drives.
TEST_F(LivePathMigrationTest, TheOffererTheCallerNamesWinsMigrationGlareWhateverThePeerIdOrder) {
  MakeEnds();
  auto nested = EstablishNestedPairPath();
  ASSERT_TRUE(nested) << nested.error().message;
  const bool b_offers = !LocalWinsLivePathGlare(false, false, harness_->peer_id_b, harness_->peer_id_a);
  // The offerer is the PeerId loser. A dials either way (B has no route to A but the nested link A made).
  call_ = a_->Place(harness_->peer_id_b, tag_, /*offerer=*/!b_offers);
  harness_->PumpUntil([&] { return call_.log->ready.load() && B() && B().log->ready.load(); }, 2500);
  ASSERT_TRUE(call_.log->ready.load());
  ConnectDirectLink();
  LiveCallEnd::Call offerer = b_offers ? B() : call_;
  LiveCallEnd::Call answerer = b_offers ? call_ : B();
  ASSERT_EQ(offerer.set->State().phase, LivePathState::Phase::Ready);
  Result off_moved;
  Result ans_moved;
  offerer.set->MigrateTo(LivePathSpec{}, 2s, off_moved.Fn());
  answerer.set->MigrateTo(LivePathSpec{}, 2s, ans_moved.Fn());
  for (int i = 0; i < 400 && !(off_moved.done.load() && ans_moved.done.load()); ++i) {
    harness_->PumpAll();
  }
  ASSERT_TRUE(off_moved.done.load() && ans_moved.done.load());
  EXPECT_TRUE(off_moved.ok()) << "the offerer drives: " << off_moved.Message();
  EXPECT_FALSE(ans_moved.ok()) << "the answerer's own attempt yields";
  harness_->PumpUntil([&] { return answerer.set->State().active_kind == PeerLinkKind::Direct; }, 500);
  EXPECT_EQ(offerer.set->State().active_kind, PeerLinkKind::Direct);
  EXPECT_EQ(answerer.set->State().active_kind, PeerLinkKind::Direct);
}

// TX-only escalation, make-before-break: a set on a direct link moves onto the relay; the automatic upgrade never
// takes it back onto the link it left.
TEST_F(LivePathMigrationTest, MovedToTheRelayItStaysOffTheLinkItLeft) {
  LiveRelayedCallWithDirectLink();
  Result to_direct;
  call_.set->MigrateTo(direct_link_, to_direct.Fn());
  ASSERT_TRUE(SendUntil([&] { return to_direct.done.load() && BKind() == PeerLinkKind::Direct; }));
  ASSERT_TRUE(to_direct.ok()) << to_direct.Message();
  ASSERT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return !AState().retiring && !BState().retiring;
      },
      4s));
  call_.set->SetAutoUpgrade(true);
  B().set->SetAutoUpgrade(true);
  Result to_relay;
  LivePathSpec relayed;
  relayed.reach.exclude_direct = true;
  B().set->MigrateTo(relayed, 2s, to_relay.Fn());
  ASSERT_TRUE(SendUntil([&] { return to_relay.done.load() && AKind() == PeerLinkKind::Relayed; }));
  ASSERT_TRUE(to_relay.ok()) << to_relay.Message();
  EXPECT_EQ(AKind(), PeerLinkKind::Relayed);
  EXPECT_EQ(BKind(), PeerLinkKind::Relayed);
  EXPECT_FALSE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() == PeerLinkKind::Direct || BKind() == PeerLinkKind::Direct;
      },
      1500ms));
}

// A session survives its relay's silence with a direct path: a relayed set whose peer becomes reachable over a
// direct link moves there by itself (auto-upgrade, told by the link event first); the relay then goes silent unnoticed.
TEST_F(LivePathMigrationTest, AutoUpgradeMovesARelayedSetOntoADirectLinkAndTheRelayMayGoSilent) {
  LiveRelayedCallWithDirectLink(/*with_direct=*/false);
  call_.set->SetAutoUpgrade(true);
  B().set->SetAutoUpgrade(true);
  ConnectDirectLink();
  harness_->PumpUntil([&] { return call_.log->direct_available.load() > 0; }, 200);
  EXPECT_GT(call_.log->direct_available.load(), 0) << "the link event was told";
  ASSERT_TRUE(SendUntil([&] { return AKind() == PeerLinkKind::Direct && BKind() == PeerLinkKind::Direct; }));
  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 40; ++i) {
    harness_->clock->Advance(250);
    SendNext();
    harness_->PumpAll();
  }
  EXPECT_EQ(AState().phase, LivePathState::Phase::Ready);
  EXPECT_EQ(BState().phase, LivePathState::Phase::Ready);
  ExpectMediaFlows("frames keep flowing on the direct path");
}

// ---- relay-only holds everywhere -------------------------------------------------------------------------------------

using LivePathRelayOnlyTest = LivePathCircuitTest;

// A quiet rebind once could land a relay-only call on a direct link. A relay-only set whose relay dies with a
// direct link to the peer up does not take it: the loss is reported and the set waits for a relayed path.
TEST_F(LivePathRelayOnlyTest, AQuietRebindNeverTakesADirectLink) {
  b_options_ = {};
  MakeEnds();
  b_->answer_relay_only = true;
  LivePathSpec spec;
  spec.relay_only = true;
  LiveRelayedCallWithDirectLink(/*with_direct=*/true, spec);
  ASSERT_TRUE(AState().relay_only);
  ASSERT_TRUE(BState().relay_only);
  HearEachOther();
  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 60 && !(AState().reconnecting && BState().reconnecting); ++i) {
    harness_->clock->Advance(250);
    SendNext();
    harness_->PumpAll();
  }
  ASSERT_TRUE(AState().reconnecting);
  ASSERT_TRUE(BState().reconnecting);
  // No relayed link to rebind onto (the direct one is no target): the loss is told at once, not after a rebind's grace.
  EXPECT_TRUE(PumpVirtualUntil([&] { return call_.log->lost.load() > 0 && B().log->lost.load() > 0; },
                               std::chrono::milliseconds(kLivePathQuietRebindGraceMs / 4)));
  (void)PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      std::chrono::milliseconds(kLivePathQuietRebindGraceMs + 500));
  EXPECT_NE(AKind(), PeerLinkKind::Direct);
  EXPECT_NE(BKind(), PeerLinkKind::Direct);
  EXPECT_EQ(call_.log->lost.load(), 1);
  EXPECT_EQ(B().log->lost.load(), 1);
  EXPECT_EQ(call_.log->path_changes.load(), 0) << "never moved onto the direct link";
}

// A relay-only set never upgrades: auto-upgrade on, a direct link up — it stays relayed, is not told of the direct
// link, and refuses an explicit move there.
TEST_F(LivePathRelayOnlyTest, AutoUpgradeAndMovesNeverTakeADirectLink) {
  LivePathSpec spec;
  spec.relay_only = true;
  LiveRelayedCallWithDirectLink(/*with_direct=*/false, spec);
  call_.set->SetAutoUpgrade(true, 100ms);
  ConnectDirectLink();
  EXPECT_FALSE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() != PeerLinkKind::Relayed;
      },
      2s));
  EXPECT_EQ(call_.log->direct_available.load(), 0);
  Result by_link;
  call_.set->MigrateTo(direct_link_, by_link.Fn());
  Result by_spec;
  call_.set->AddStandby(LivePathSpec{}, 2s, by_spec.Fn());
  harness_->PumpUntil([&] { return by_link.done.load() && by_spec.done.load(); }, 500);
  EXPECT_EQ(by_link.err.load(), LivePathErr::RelayOnly);
  EXPECT_FALSE(by_spec.ok()) << "the reach was asked with exclude_direct: only the relayed link, the active one";
  EXPECT_EQ(by_spec.err.load(), LivePathErr::AlreadyOnLink);
  EXPECT_EQ(AKind(), PeerLinkKind::Relayed);
}

// The peer (not relay-only, or an older build) asks a relay-only set onto a direct link: refused, it stays relayed.
TEST_F(LivePathRelayOnlyTest, APeersMoveOntoADirectLinkIsRefused) {
  MakeEnds();
  b_->answer_relay_only = true;
  LiveRelayedCallWithDirectLink();
  ASSERT_TRUE(BState().relay_only);
  Result moved;
  call_.set->MigrateTo(direct_link_, moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return moved.done.load(); }));
  EXPECT_EQ(moved.err.load(), LivePathErr::PeerRefused);
  EXPECT_NE(moved.Message().find("relay only"), std::string::npos) << moved.Message();
  EXPECT_EQ(AKind(), PeerLinkKind::Relayed);
  EXPECT_EQ(BKind(), PeerLinkKind::Relayed);
  ExpectMediaFlows("the call is unharmed");
}

// ---- a relayed session under disturbance
// -----------------------------------------------------------------------------

class RelayedSessionDisturbanceTest : public LivePathCircuitTest {
protected:
  bool SessionLive() {
    LiveRelayedCallWithDirectLink(/*with_direct=*/false);
    return !HasFatalFailure() && FrameReaches({0x01}, 1);
  }

  /** A frame A → B with `payload` arrives. */
  bool FrameReaches(const std::vector<uint8_t>& payload, const uint32_t seq) {
    {
      std::lock_guard lock(B().log->mu);
      B().log->last_payload.clear();
    }
    if (!call_.set->Send(LiveTestFrame(0, seq, payload))) {
      return false;
    }
    const auto arrived = [&] {
      std::lock_guard lock(B().log->mu);
      return B().log->last_payload == payload;
    };
    harness_->PumpUntil(arrived, 1500);
    return arrived();
  }

  void Reserve(CircuitClientCoordinator& circuit, const std::string& relay_key, const int lease_ms = 15000) {
    std::atomic<bool> done{false};
    (void)circuit.StartReserve(relay_key, [&](CircuitClientCoordinator::BridgeRoe) { done = true; }, lease_ms);
    harness_->PumpUntil([&] { return done.load(); }, 1500);
  }
};

TEST_F(RelayedSessionDisturbanceTest, OffererReserveOnCarryingRelayKeepsAudio) {
  ASSERT_TRUE(SessionLive());
  Reserve(*circuit_a_, "relay");
  EXPECT_TRUE(FrameReaches({0x02, 0x02}, 2)) << "caller→callee frames lost after reserve on the carrying relay";
}

// Both ends parked on R before the call; A renews on R and on B every 10 s while earlier leases expire.
TEST_F(RelayedSessionDisturbanceTest, RenewalsOverTimeKeepAudioBothWays) {
  CircuitClientCoordinator circuit_b(*harness_->runtime_b);
  circuit_b.Start();
  Reserve(circuit_b, "relay");
  Reserve(*circuit_a_, "relay");
  ASSERT_TRUE(SessionLive());
  for (int round = 0; round < 4; ++round) {
    for (int i = 0; i < 40; ++i) { // 10 s of Amp time
      harness_->clock->Advance(250);
      harness_->PumpAll();
    }
    Reserve(*circuit_a_, "relay");
    Reserve(*circuit_a_, harness_->peer_id_b);
    Reserve(circuit_b, "relay");
    const auto tag = static_cast<uint8_t>(0x10 + round);
    EXPECT_TRUE(FrameReaches({tag, tag}, 10u + static_cast<uint32_t>(round))) << "lost after renewal round " << round;
    EXPECT_EQ(AState().phase, LivePathState::Phase::Ready) << round;
    EXPECT_EQ(BState().phase, LivePathState::Phase::Ready) << round;
  }
  circuit_b.Stop();
}

// Real-time lease expiry (the circuit coordinator's leases use steady_clock): 300 ms leases renewed every 200 ms.
TEST_F(RelayedSessionDisturbanceTest, LeaseExpiryDuringSessionKeepsAudio) {
  CircuitClientCoordinator circuit_b(*harness_->runtime_b);
  circuit_b.Start();
  Reserve(circuit_b, "relay", 300);
  Reserve(*circuit_a_, "relay", 300);
  ASSERT_TRUE(SessionLive());
  for (int round = 0; round < 12; ++round) {
    const auto until = std::chrono::steady_clock::now() + 200ms;
    while (std::chrono::steady_clock::now() < until) {
      harness_->PumpAll();
      std::this_thread::sleep_for(2ms);
    }
    Reserve(*circuit_a_, "relay", 300);
    Reserve(*circuit_a_, harness_->peer_id_b, 300);
    Reserve(circuit_b, "relay", 300);
    const auto tag = static_cast<uint8_t>(0x20 + round);
    ASSERT_TRUE(FrameReaches({tag, tag}, 20u + static_cast<uint32_t>(round))) << "lost after lease round " << round;
  }
  circuit_b.Stop();
}

// ~2 s blackout on the relay hop (longer than reliable retransmits) must not wedge one direction.
TEST_F(RelayedSessionDisturbanceTest, BurstLossOnRelayRecovers) {
  ASSERT_TRUE(SessionLive());
  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 40; ++i) {
    (void)call_.set->Send(LiveTestFrame(0, 100u + static_cast<uint32_t>(i), {0x55}));
    harness_->clock->Advance(50);
    harness_->PumpAll();
  }
  harness_->io_r->SetDropRate(0.0);
  for (int i = 0; i < 40; ++i) {
    harness_->clock->Advance(50);
    harness_->PumpAll();
  }
  EXPECT_TRUE(FrameReaches({0x66, 0x66}, 200)) << "caller→callee did not recover after burst loss";
  EXPECT_EQ(BState().phase, LivePathState::Phase::Ready);
}

// The hop bound the dialer's carrier as reliable while the dialer sends it best effort: one lost caller frame wedged
// caller→callee (dogfooding). 20 % uplink loss must not.
TEST_F(RelayedSessionDisturbanceTest, OffererUplinkLossDoesNotWedgeOffererToAnswerer) {
  ASSERT_TRUE(SessionLive());
  harness_->io_a->SetRngSeed(7);
  harness_->io_a->SetDropRate(0.2);
  for (int i = 0; i < 60; ++i) {
    (void)call_.set->Send(LiveTestFrame(0, 300u + static_cast<uint32_t>(i), {0x77}));
    harness_->clock->Advance(20);
    harness_->PumpAll();
  }
  harness_->io_a->SetDropRate(0.0);
  EXPECT_TRUE(FrameReaches({0x78, 0x78}, 400)) << "caller→callee wedged after caller uplink loss";
  EXPECT_EQ(BState().phase, LivePathState::Phase::Ready);
}

TEST_F(RelayedSessionDisturbanceTest, OffererReserveOnAnswererViaCarrierKeepsAudio) {
  ASSERT_TRUE(SessionLive());
  Reserve(*circuit_a_, harness_->peer_id_b);
  EXPECT_TRUE(FrameReaches({0x03, 0x03}, 3)) << "caller→callee lost after reserve on the callee via nested carrier";
}

} // namespace
} // namespace pp::mesh
