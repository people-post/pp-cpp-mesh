// The live paths between two peers on one link: opening a call's set, serving inbound ones by class, many sets at once,
// and what the call layer's tests checked of the mechanics — a placeholder that ends, an alias
// move, a lost datagram, sends racing a link drop, a redial past a stale link, the ready deadline, a timer clock apart
// from Amp's. On the mesh's VirtualClock harness (AmpMeshHarness).
#include "mesh/live/LivePaths.h"

#include "amp/link/AmpRuntime.h"
#include "amp/testing/LinkFaults.h"
#include "mesh/live/LivePathPort.h"
#include "mesh/l4/shared/MediaFrame.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"
#include "mesh/testing/live_paths_harness.h"
#include "mesh/types/MediaChannel.h"
#include "mesh/testing/lane_held.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <optional>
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
  LivePathDone Fn() {
    return [this](LivePathRoe r) {
      err = r ? LivePathErr::Ok : r.error().GetCode();
      done = true;
    };
  }
};

class LivePathsTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    auto created = test::AmpMeshHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created));
    harness_ = std::move(*created);
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("b", harness_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_b->RegisterEndpoint("a", harness_->ma_a)));
    Make();
  }

  void Make(LivePaths::Options options = {}) {
    if (a_) {
      a_->Stop();
    }
    if (b_) {
      b_->Stop();
    }
    a_ = std::make_unique<LiveCallEnd>(*harness_->runtime_a, options);
    b_port_ = std::make_shared<test::RecordingLivePathPort>(
        AmpLivePathPort(*harness_->runtime_b, test::WithTestProtocol(options).protocol));
    b_ = std::make_unique<LiveCallEnd>(*harness_->runtime_b, b_port_, options);
    ASSERT_TRUE(a_->Serve());
    ASSERT_TRUE(b_->Serve());
  }

  void TearDown() override {
    a_.reset();
    b_.reset();
    harness_.reset();
  }

  /** Pumps until `done` while `budget` of virtual time passes, 5 ms a round (every path timer is on that clock). */
  bool PumpVirtualUntil(const std::function<bool()>& done, const std::chrono::milliseconds budget) {
    constexpr int64_t kRoundMs = 5;
    for (int64_t passed = 0; !done() && passed < budget.count(); passed += kRoundMs) {
      harness_->PumpBoth(); // advances the clock 1 ms
      harness_->clock->Advance(kRoundMs - 1);
    }
    return done();
  }

  /** A call A → B ("b"), both ends ready. */
  LiveCallEnd::Call ReadyCall(const std::string& tag) {
    auto call = a_->Place("b", tag, /*offerer=*/true);
    harness_->PumpUntil([&] { return call.log->ready.load() && b_->Get(tag) && b_->Get(tag).log->ready.load(); });
    EXPECT_TRUE(call.log->ready.load()) << tag;
    EXPECT_TRUE(b_->Get(tag) && b_->Get(tag).log->ready.load()) << tag;
    return call;
  }

  /** Closes A's link to B's association (as a NAT rebind or an eviction would; Amp's LinkFaults). */
  bool CloseLinkOnA() {
    return pp::amp::testing::LoseAssociation(*harness_->runtime_a, harness_->runtime_a->SnapshotByDialKey("b").handle,
                                             pp::amp::testing::AssociationLoss::TellPeer);
  }

  std::unique_ptr<test::AmpMeshHarness> harness_;
  std::unique_ptr<LiveCallEnd> a_;
  std::unique_ptr<LiveCallEnd> b_;
  /** B's port, recording the channels it hands over (their classes). */
  std::shared_ptr<test::RecordingLivePathPort> b_port_;
};

// An inbound control channel is held until its first message; one that ends first carries nothing and is dropped
// (placeholders once stayed for the process's lifetime).
TEST_F(LivePathsTest, AControlChannelThatEndsBeforeItsFirstMessageIsDropped) {
  for (int round = 0; round < 3; ++round) {
    std::optional<uint32_t> channel;
    harness_->runtime_a->OpenChannel("b", test::kLiveTestProtocolId, pp::amp::CallMediaControlChannelPolicy(),
                                     [&](const pp::amp::ChannelRoe& ch) {
                                       if (ch.isOk()) {
                                         channel = ch.value();
                                       }
                                     });
    harness_->PumpUntil([&] { return b_->paths->PlaceholderCountForTest() == 1; });
    ASSERT_TRUE(channel.has_value());
    ASSERT_EQ(b_->paths->PlaceholderCountForTest(), 1u) << "round " << round;
    const pp::amp::LinkHandle link = harness_->runtime_a->SnapshotByDialKey("b").handle;
    ASSERT_TRUE(link.valid());
    ASSERT_TRUE(static_cast<bool>(pp::amp::testing::CloseChannelFromBelow(*harness_->runtime_a, link, *channel)));
    harness_->PumpUntil([&] { return b_->paths->PlaceholderCountForTest() == 0; });
    EXPECT_EQ(b_->paths->PlaceholderCountForTest(), 0u) << "round " << round;
    EXPECT_EQ(b_->paths->SetCount(), 0u);
  }
}

// A product names its own protocol (v11.5, LivePathProtocol): the mesh carries each as it is named. Two ends on
// "/test/live/1" talk; the fixture's ends, on the test protocol, never see it, and do not answer it.
TEST_F(LivePathsTest, AProductCarriesItsOwnProtocolOnThePaths) {
  LivePaths::Options own;
  own.protocol = LivePathProtocol{"/test/live/1", LivePathPolicies()};
  LiveCallEnd a_own(*harness_->runtime_a, own);
  LiveCallEnd b_own(*harness_->runtime_b, own);
  ASSERT_TRUE(a_own.paths && b_own.paths);
  ASSERT_TRUE(b_own.Serve());

  auto call = a_own.Place("b", "own-1", /*offerer=*/true);
  harness_->PumpUntil([&] { return call.log->ready.load() && b_own.Get("own-1").log->ready.load(); });
  EXPECT_TRUE(call.log->ready.load());
  EXPECT_TRUE(b_own.Get("own-1").log->ready.load());
  EXPECT_EQ(b_own.inbound_hellos.load(), 1);
  EXPECT_EQ(b_->inbound_hellos.load(), 0) << "the call's end serves the call's protocol, not this one";
  call.set->Close(true);

  b_own.Stop();                                       // no end serves "/test/live/1" on B now
  harness_->runtime_b->SetRefuseUnhandledOpens(true); // as a product host does (the harness takes them by default)
  auto refused = a_own.Place("b", "own-2", /*offerer=*/true, {}, std::chrono::milliseconds(3000));
  harness_->PumpUntil([&] { return refused.log->open_err.load() != LivePathErr::Ok; });
  EXPECT_NE(refused.log->open_err.load(), LivePathErr::Ok) << "B serves no such protocol";
  EXPECT_EQ(b_->inbound_hellos.load(), 0);
  a_own.Stop();
}

// A protocol the paths cannot carry — no id, or no policy for the control or the media class — makes no service.
TEST_F(LivePathsTest, AProtocolWithoutAControlOrAMediaPolicyMakesNoService) {
  const LivePathProtocol no_media{test::kLiveTestProtocolId, {pp::amp::CallMediaControlChannelPolicy()}};
  EXPECT_FALSE(IsLivePathProtocol(no_media));
  EXPECT_EQ(AmpLivePathPort(*harness_->runtime_a, no_media), nullptr);
  const LivePathProtocol no_id{"", LivePathPolicies()};
  EXPECT_FALSE(IsLivePathProtocol(no_id));
  EXPECT_FALSE(IsLivePathProtocol(LivePathProtocol{})) << "no default (v12): the caller names its protocol";
  EXPECT_EQ(AmpLivePathPort(*harness_->runtime_a, LivePathProtocol{}), nullptr);
  EXPECT_TRUE(IsLivePathProtocol(test::LiveTestProtocol()));
}

// A hello and audio round trip, the paths' half: control opens, the call's own messages pass up unread, media
// opens after the answer, and sealed frames go both ways unchanged (the caller seals and opens them).
TEST_F(LivePathsTest, ACallOpensControlThenMediaAndSealedFramesFlowBothWays) {
  auto call = ReadyCall("call-open");
  EXPECT_TRUE(call.log->control_open.load());
  auto answer = b_->Get("call-open");
  {
    std::lock_guard lock(answer.log->mu);
    EXPECT_TRUE(answer.log->control.empty()) << "the hello was the first message: handed over, not replayed";
  }
  {
    std::lock_guard lock(call.log->mu);
    ASSERT_EQ(call.log->control.size(), 1u);
    EXPECT_EQ(call.log->control[0], test::kLiveHelloAck) << "the peer's answer came up as it was sent";
  }
  const LivePathState a_state = call.set->State();
  EXPECT_EQ(a_state.phase, LivePathState::Phase::Ready);
  EXPECT_EQ(a_state.active_kind, PeerLinkKind::Direct);
  EXPECT_EQ(a_state.peer_id, harness_->peer_id_b) << "the dial key gave way to the link's PeerId";
  const LivePathState b_state = answer.set->State();
  EXPECT_TRUE(b_state.inbound);
  EXPECT_TRUE(b_state.accepted);
  EXPECT_EQ(b_state.tag, "call-open");

  const ByteVector key(32, 0x42);
  MediaDataFrame frame;
  frame.channel_id = 0;
  frame.channel_type = MediaChannelTypeFor(0);
  frame.seq = 7;
  frame.instance = 99;
  const std::vector<uint8_t> opus = {0x0d, 0x1e, 0xc7};
  ASSERT_TRUE(SealMediaFrame(key, "frames|pair", 1, frame, opus));
  ASSERT_TRUE(call.set->Send(EncodeMediaDataFrame(frame)));
  harness_->PumpUntil([&] { return answer.log->Frames() == 1; });
  ASSERT_EQ(answer.log->Frames(), 1u);
  {
    std::lock_guard lock(answer.log->mu);
    MediaDataFrame in;
    in.channel_id = 0;
    in.seq = 7;
    in.instance = 99;
    in.channel_type = MediaChannelTypeFor(0);
    in.payload = answer.log->last_payload;
    auto opened = OpenMediaFrame(key, "frames|pair", 1, in);
    ASSERT_TRUE(opened) << opened.error().message;
    EXPECT_EQ(*opened, opus);
  }
  ASSERT_TRUE(answer.set->Send(LiveTestFrame(0, 1)));
  harness_->PumpUntil([&] { return call.log->Frames() == 1; });
  EXPECT_EQ(call.log->Seqs(), std::vector<uint32_t>{1});
  EXPECT_TRUE(call.set->Counters().available);
}

// A port per class (Amp v7.7): the answering end binds the call's control as RealtimeControl and its media as Realtime
// (one policy would make the media reliable, or the control lose its keepalive), and turns a class it has no policy
// for away.
TEST_F(LivePathsTest, InboundChannelsAreBoundWithTheirClassesPolicyAndAnUnservedClassIsRefused) {
  ReadyCall("call-classes");
  size_t control = 0;
  size_t media = 0;
  const pp::amp::LinkHandle link = harness_->runtime_b->SnapshotByPeerId(harness_->peer_id_a).handle;
  ASSERT_TRUE(link.valid());
  for (const auto& seen : b_port_->Channels()) {
    if (seen.link != link ||
        harness_->runtime_b->GetChannelState(link, seen.channel_id) != pp::amp::ChannelState::Open) {
      continue;
    }
    control += seen.cls == pp::amp::ChannelClass::RealtimeControl ? 1 : 0;
    media += seen.cls == pp::amp::ChannelClass::Realtime ? 1 : 0;
  }
  EXPECT_EQ(control, 1u);
  EXPECT_EQ(media, 1u);

  std::optional<pp::amp::ChannelOpenRoe> answered;
  harness_->runtime_a->PostToIo([&] {
    harness_->runtime_a->OpenChannel(
        "b", test::kLiveTestProtocolId, pp::amp::BulkChannelPolicy(false), [&](const pp::amp::ChannelRoe& ch) {
          if (!ch) {
            answered = pp::CodedFailure<pp::amp::ChannelOpenErr>::Of(pp::amp::ChannelOpenErr::Refused, "");
            return;
          }
          harness_->runtime_a->AwaitChannelOpen("b", ch.value(), 2s, [&](pp::amp::ChannelOpenRoe r) { answered = r; });
        });
  });
  harness_->PumpUntil([&] { return answered.has_value(); });
  ASSERT_TRUE(answered.has_value());
  EXPECT_FALSE(*answered) << "a Bulk channel on the call's protocol is refused";
  EXPECT_EQ(b_->paths->PlaceholderCountForTest(), 0u);
}

// Many calls at once (a caller's one-call-at-a-time rule is its own policy): each set its own control, media, de-dupe
// and end; closing one leaves the others.
TEST_F(LivePathsTest, ManySetsRunAtOnceEachOnItsOwnChannels) {
  std::vector<LiveCallEnd::Call> calls;
  for (int i = 0; i < 4; ++i) {
    calls.push_back(ReadyCall("call-many-" + std::to_string(i)));
  }
  EXPECT_EQ(a_->paths->SetCount(), 4u);
  EXPECT_EQ(b_->paths->SetCount(), 4u);
  for (uint32_t seq = 1; seq <= 5; ++seq) {
    for (size_t i = 0; i < calls.size(); ++i) {
      ASSERT_TRUE(calls[i].set->Send(LiveTestFrame(0, seq * 10 + static_cast<uint32_t>(i))));
    }
    harness_->PumpBoth();
  }
  harness_->PumpUntil([&] {
    for (size_t i = 0; i < calls.size(); ++i) {
      if (b_->Get("call-many-" + std::to_string(i)).log->Frames() < 5) {
        return false;
      }
    }
    return true;
  });
  for (size_t i = 0; i < calls.size(); ++i) {
    const auto seqs = b_->Get("call-many-" + std::to_string(i)).log->Seqs();
    ASSERT_EQ(seqs.size(), 5u) << i;
    for (uint32_t k = 0; k < 5; ++k) {
      EXPECT_EQ(seqs[k], (k + 1) * 10 + i) << "call " << i << " got only its own frames";
    }
  }

  calls[1].set->Close(/*say_bye=*/true);
  auto ended = b_->Get("call-many-1");
  harness_->PumpUntil([&] { return ended.log->byes.load() == 1 && b_->paths->SetCount() == 3; });
  EXPECT_EQ(ended.log->byes.load(), 1) << "the bye came up to the peer's call";
  EXPECT_EQ(a_->paths->SetCount(), 3u);
  EXPECT_EQ(b_->paths->SetCount(), 3u);
  ASSERT_TRUE(calls[2].set->Send(LiveTestFrame(0, 999)));
  harness_->PumpUntil([&] { return b_->Get("call-many-2").log->Frames() == 6; });
  EXPECT_EQ(b_->Get("call-many-2").log->Frames(), 6u) << "the others carry on";
  EXPECT_EQ(b_->Get("call-many-2").log->lost.load(), 0);
}

// Two sets for one call (both ends dialed at once): the paths keep them apart; which one the call keeps is its glare
// (the caller's). Closing one with a bye ends only its counterpart.
TEST_F(LivePathsTest, TwoSetsForOneCallCoexistUntilTheCallKeepsOne) {
  ReadyCall("call-warm").set->Close(true); // the link is up (two dials at once are the link's election, not this)
  harness_->PumpUntil([&] { return a_->paths->SetCount() == 0 && b_->paths->SetCount() == 0; });
  auto from_a = a_->Place("b", "call-dual", /*offerer=*/true);
  auto from_b = b_->Place("a", "call-dual", /*offerer=*/false);
  harness_->PumpUntil([&] { return from_a.log->ready.load() && from_b.log->ready.load(); });
  ASSERT_TRUE(from_a.log->ready.load()) << LivePathErrName(from_a.log->open_err.load());
  ASSERT_TRUE(from_b.log->ready.load()) << LivePathErrName(from_b.log->open_err.load());
  harness_->PumpUntil([&] { return a_->paths->SetCount() == 2 && b_->paths->SetCount() == 2; });
  EXPECT_EQ(a_->paths->SetCount(), 2u);
  EXPECT_EQ(b_->paths->SetCount(), 2u);
  from_b.set->Close(/*say_bye=*/true); // B yields its own dial
  harness_->PumpUntil([&] { return a_->paths->SetCount() == 1 && b_->paths->SetCount() == 1; });
  EXPECT_EQ(a_->paths->SetCount(), 1u);
  EXPECT_EQ(b_->paths->SetCount(), 1u);
  ASSERT_TRUE(from_a.set->Send(LiveTestFrame(0, 1)));
  auto kept = b_->Get("call-dual"); // B's answer to A's dial (the later Serve registration)
  harness_->PumpUntil([&] { return kept.log->Frames() == 1; });
  EXPECT_EQ(kept.log->Frames(), 1u);
}

// A Connected link's dial alias moves (one alias per link); the set is bound to the link by handle, so the move costs
// it nothing.
TEST_F(LivePathsTest, AnAliasMoveKeepsTheSetAlive) {
  auto call = ReadyCall("call-alias");
  ASSERT_TRUE(static_cast<bool>(harness_->runtime_b->RegisterEndpoint("moved-alias", harness_->ma_a)));
  std::atomic<bool> assoc_done{false};
  harness_->runtime_b->PostToIo([&] {
    harness_->runtime_b->EnsureAssociation("moved-alias", [&](pp::amp::LinkRoe) { assoc_done.store(true); });
  });
  harness_->PumpUntil([&] { return assoc_done.load(); });
  ASSERT_TRUE(harness_->runtime_b->SnapshotByDialKey("moved-alias").handle.valid());
  (void)PumpVirtualUntil([] { return false; }, 2500ms);
  auto answer = b_->Get("call-alias");
  EXPECT_EQ(answer.log->gone.load(), 0);
  EXPECT_EQ(answer.set->State().phase, LivePathState::Phase::Ready);
  ASSERT_TRUE(call.set->Send(LiveTestFrame(0, 1)));
  harness_->PumpUntil([&] { return answer.log->Frames() > 0; });
  EXPECT_GT(answer.log->Frames(), 0u);
}

// pp-specs traffic-classes TC001/TC014: a call's audio and video share one media channel, and each frame goes as its
// own class, so the runtime's counts tell them apart and background transfers know a call is live.
TEST_F(LivePathsTest, AudioAndVideoFramesGoAsTheirClasses) {
  auto call = ReadyCall("call-traffic");
  const auto before = harness_->runtime_a->TrafficByClass();
  ASSERT_TRUE(call.set->Send(LiveTestFrame(kMediaChannelAudio, 1)));
  ASSERT_TRUE(call.set->Send(LiveTestFrame(VideoChannel(kDefaultVideoLevel), 1)));
  ASSERT_TRUE(call.set->Send(LiveTestFrame(VideoChannel(kDefaultVideoLevel), 2)));
  auto answer = b_->Get("call-traffic");
  harness_->PumpUntil([&] { return answer.log->Frames() >= 3; });
  const auto after = harness_->runtime_a->TrafficByClass();
  using pp::amp::TrafficClass;
  EXPECT_EQ(after.Of(TrafficClass::Audio).frames - before.Of(TrafficClass::Audio).frames, 1u);
  EXPECT_GE(after.Of(TrafficClass::LiveVideo).frames - before.Of(TrafficClass::LiveVideo).frames, 2u);
  EXPECT_TRUE(harness_->runtime_a->TransferBudget(TrafficClass::Background).paused) << "a call is live";
}

// pp-specs traffic-classes TC006: the call reads what it may send on its active path (Amp's SendBudget): a clear path
// has no limit and no congestion; a set closed has no budget.
TEST_F(LivePathsTest, AReadyCallReadsItsPathsSendBudget) {
  auto call = ReadyCall("call-budget");
  harness_->PumpUntil([&] { return call.set->SendBudget().has_value(); });
  const auto budget = call.set->SendBudget();
  ASSERT_TRUE(budget.has_value());
  EXPECT_FALSE(budget->congested);
  EXPECT_EQ(budget->bytes_per_s, 0u) << "clear: no limit known";
  call.set->Close(false);
  harness_->PumpBoth();
  EXPECT_FALSE(call.set->SendBudget().has_value());
}

// Media rides best effort; one lost datagram costs one frame, not the rest.
TEST_F(LivePathsTest, OneLostDatagramCostsOneFrame) {
  auto call = ReadyCall("call-loss");
  constexpr uint32_t kFrames = 300; // past the replay window after the hole
  for (uint32_t i = 1; i <= kFrames; ++i) {
    if (i == 10) {
      harness_->io_a->DropNext(1);
    }
    ASSERT_TRUE(call.set->Send(LiveTestFrame(0, i)));
    harness_->PumpBoth();
  }
  auto answer = b_->Get("call-loss");
  harness_->PumpUntil([&] { return answer.log->Frames() >= kFrames - 1; }, 200);
  EXPECT_GE(answer.log->Frames(), kFrames - 1);
}

// A capture thread keeps sending while the pump drops the link under the set (orphaning its sessions) and the set
// starts reconnecting. Surviving it is the assertion (TSan, ASan).
TEST_F(LivePathsTest, SendsFromAnotherThreadSurviveTheLinkDropping) {
  auto call = ReadyCall("call-send-vs-drop");
  std::atomic<bool> stop{false};
  std::atomic<int> sent{0};
  std::thread capture([&] {
    uint32_t seq = 0;
    while (!stop.load(std::memory_order_acquire)) {
      if (call.set->Send(LiveTestFrame(0, ++seq, std::vector<uint8_t>(160, 0x11)))) {
        sent.fetch_add(1, std::memory_order_relaxed);
      }
      std::this_thread::yield();
    }
  });
  struct StopCapture {
    std::atomic<bool>& stop;
    std::thread& thread;
    ~StopCapture() {
      stop.store(true, std::memory_order_release);
      if (thread.joinable()) {
        thread.join();
      }
    }
  } stop_capture{stop, capture};
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (sent.load() < 20 && std::chrono::steady_clock::now() < deadline) {
    harness_->PumpBoth();
    std::this_thread::sleep_for(1ms);
  }
  ASSERT_GE(sent.load(), 20);
  ASSERT_TRUE(CloseLinkOnA()) << "no live link to b";
  for (int i = 0; i < 50; ++i) {
    harness_->PumpBoth();
    std::this_thread::sleep_for(1ms);
  }
  call.set->Close(false);
  harness_->PumpBoth();
}

// A evicted the link while B still holds it; A's next call redials and B takes it (not as a duplicate of its stale
// link).
TEST_F(LivePathsTest, ANewCallAfterThePeerSilentlyDroppedTheLinkConnects) {
  auto first = ReadyCall("call-zombie-1");
  first.set->Close(/*say_bye=*/true);
  for (int i = 0; i < 5; ++i) {
    harness_->PumpBoth();
  }
  {
    // Silently: B is told nothing and keeps its link (stale).
    ASSERT_TRUE(pp::amp::testing::LoseAssociation(*harness_->runtime_a,
                                                  harness_->runtime_a->SnapshotByDialKey("b").handle,
                                                  pp::amp::testing::AssociationLoss::Silent));
  }
  for (int i = 0; i < 5; ++i) {
    harness_->PumpBoth();
  }
  ASSERT_FALSE(harness_->runtime_a->SnapshotByDialKey("b").handle.valid());
  ASSERT_TRUE(harness_->runtime_b->SnapshotByPeerId(harness_->peer_id_a).handle.valid())
      << "B still holds its stale link";
  auto second = ReadyCall("call-zombie-2");
  EXPECT_TRUE(second.log->ready.load());
}

// A set that is not ready within its open's deadline goes (Timeout); the peer's inbound set that was never accepted
// goes after its own 15 s, telling nobody.
TEST_F(LivePathsTest, NotReadyInTimeTheSetIsGone) {
  b_->paths->StopServing();
  ASSERT_TRUE(b_->paths->Serve([](std::shared_ptr<LivePathSet>, const std::string&, const std::vector<uint8_t>&) {
    // Never answers (the key never lands).
  }));
  auto call = a_->Place("b", "call-timeout", true, {}, 2000ms);
  ASSERT_TRUE(PumpVirtualUntil([&] { return call.log->gone.load() > 0; }, 3s));
  EXPECT_TRUE(call.log->control_open.load());
  EXPECT_EQ(call.log->gone_why.load(), LivePathsGone::Timeout);
  EXPECT_EQ(a_->paths->SetCount(), 0u);
  EXPECT_EQ(call.set->State().phase, LivePathState::Phase::Closed);
  ASSERT_TRUE(PumpVirtualUntil([&] { return b_->paths->SetCount() == 0; }, 16s)) << "the unanswered inbound set went";
}

// A set closed while it opens answers its open Closed and tells its events nothing; the peer's half goes with its
// channel.
TEST_F(LivePathsTest, AClosedSetAnswersItsOpenAndReportsNothing) {
  b_->paths->StopServing();
  ASSERT_TRUE(b_->paths->Serve([](std::shared_ptr<LivePathSet>, const std::string&, const std::vector<uint8_t>&) {}));
  auto call = a_->Place("b", "call-close-early", true);
  harness_->PumpUntil([&] { return call.log->control_open.load(); });
  ASSERT_TRUE(call.log->control_open.load());
  std::atomic<bool> media_answered{false};
  std::atomic<LivePathErr> media_err{LivePathErr::Ok};
  call.set->Close(false);
  call.set->OpenMedia([&](LivePathRoe r) {
    media_err = r ? LivePathErr::Ok : r.error().GetCode();
    media_answered = true;
  });
  harness_->PumpUntil([&] { return media_answered.load(); });
  EXPECT_EQ(media_err.load(), LivePathErr::Closed);
  (void)PumpVirtualUntil([] { return false; }, 1000ms);
  EXPECT_EQ(call.log->gone.load(), 0) << "the caller's own close is no event";
  EXPECT_EQ(call.log->lost.load(), 0);
  harness_->PumpUntil([&] { return b_->paths->SetCount() == 0; });
  EXPECT_EQ(b_->paths->SetCount(), 0u) << "the peer's half went with its control channel";
}

// Events run outside the service's lock, so they may call back in.
TEST_F(LivePathsTest, EventsMayCallTheServiceBack) {
  std::atomic<bool> state_in_event{false};
  std::atomic<bool> sent_in_event{false};
  std::shared_ptr<LivePathSet> held;
  std::mutex held_mu;
  LivePathEvents events;
  events.on_control = [&](const std::vector<uint8_t>&) {
    std::lock_guard lock(held_mu);
    held->OpenMedia({});
  };
  events.on_ready = [&]() {
    std::lock_guard lock(held_mu);
    state_in_event = held->State().phase == LivePathState::Phase::Ready;
    sent_in_event = static_cast<bool>(held->Send(LiveTestFrame(0, 1)));
  };
  LivePathSetOptions options;
  options.tag = "call-reenter";
  options.offerer = true;
  options.media_epoch = 1;
  {
    std::lock_guard lock(held_mu);
    held = a_->paths->Open("b", {}, options, 5s, events, [&](LivePathRoe opened) {
      ASSERT_TRUE(opened);
      std::lock_guard inner(held_mu);
      const std::string hello = test::LiveHello("call-reenter", true);
      held->SendControl(std::vector<uint8_t>(hello.begin(), hello.end()));
    });
  }
  harness_->PumpUntil([&] { return sent_in_event.load(); });
  EXPECT_TRUE(state_in_event.load());
  EXPECT_TRUE(sent_in_event.load());
  harness_->PumpUntil([&] { return b_->Get("call-reenter") && b_->Get("call-reenter").log->Frames() == 1; });
  held->Close(false);
  harness_->PumpBoth();
}

// Given a timer clock apart from Amp's (a product whose Amp clock is the wall clock), a step of Amp's clock neither
// ends nor stretches a reconnect window.
TEST_F(LivePathsTest, AWallClockStepLeavesTheReconnectWindowToTheTimerClock) {
  pp::adp::VirtualClock timer_clock{5'000'000};
  LivePaths::Options options;
  options.timer_clock = &timer_clock;
  Make(options);
  a_->reconnect_window = 300ms;
  b_->reconnect_window = 300ms;
  auto call = ReadyCall("call-wall-step");
  ASSERT_TRUE(CloseLinkOnA());
  ASSERT_TRUE(PumpVirtualUntil([&] { return call.set->State().reconnecting; }, 1s));
  harness_->clock->Advance(60'000); // Amp's clock jumps a minute
  (void)PumpVirtualUntil([&] { return call.log->gone.load() > 0; }, 500ms);
  EXPECT_EQ(call.log->gone.load(), 0) << "a wall-clock step ended the reconnect window";
  EXPECT_TRUE(call.set->State().reconnecting);
  timer_clock.Advance(301);
  ASSERT_TRUE(PumpVirtualUntil([&] { return call.log->gone.load() > 0; }, 200ms));
  EXPECT_EQ(call.log->gone_why.load(), LivePathsGone::ReconnectWindow);
}

// Threads (docs/THREADING.md): the lane runs on its own thread while the app's threads place calls, send, read state,
// ask for moves and close — and a capture thread sends at the same time. The service's lock is taken inside the lane's,
// never around a call out (TSan watches this one).
TEST_F(LivePathsTest, CallersOnOtherThreadsWhileTheLaneRunsOnItsOwn) {
  std::atomic<bool> stop{false};
  std::thread lane([&] {
    while (!stop.load(std::memory_order_acquire)) {
      harness_->PumpBoth();
      std::this_thread::sleep_for(100us);
    }
  });
  struct StopLane {
    std::atomic<bool>& stop;
    std::thread& thread;
    ~StopLane() {
      stop.store(true, std::memory_order_release);
      if (thread.joinable()) {
        thread.join();
      }
    }
  } stop_lane{stop, lane};
  const auto wait_for = [](const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!done() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(1ms);
    }
    return done();
  };
  for (int round = 0; round < 3; ++round) {
    const std::string tag = "call-threads-" + std::to_string(round);
    auto call = a_->Place("b", tag, /*offerer=*/true);
    ASSERT_TRUE(wait_for([&] { return call.log->ready.load() && b_->Get(tag) && b_->Get(tag).log->ready.load(); }))
        << round;
    std::atomic<bool> capturing{true};
    std::thread capture([&] {
      uint32_t seq = 1000;
      while (capturing.load(std::memory_order_acquire)) {
        (void)call.set->Send(LiveTestFrame(1, ++seq));
        std::this_thread::sleep_for(200us);
      }
    });
    for (uint32_t seq = 1; seq <= 50; ++seq) {
      (void)call.set->Send(LiveTestFrame(0, seq));
      (void)call.set->State();
      (void)call.set->Counters();
      (void)b_->Get(tag).set->State();
    }
    Result moved;
    call.set->MigrateTo(call.set->State().active_link, moved.Fn());
    call.set->SetAutoUpgrade(true);
    EXPECT_TRUE(wait_for([&] { return moved.done.load(); }));
    EXPECT_EQ(moved.err.load(), LivePathErr::AlreadyOnLink);
    EXPECT_TRUE(wait_for([&] { return b_->Get(tag).log->Frames() >= 40; })) << "frames sent while the lane ran";
    capturing.store(false, std::memory_order_release);
    capture.join();
    call.set->Close(/*say_bye=*/true);
    EXPECT_TRUE(wait_for([&] { return a_->paths->SetCount() == 0 && b_->paths->SetCount() == 0; })) << round;
  }
}

// A call's frames and counters never wait for the lane: while another thread holds the lane's turn, a frame is posted
// (at most so many waiting) and, the link state published (as a product's mesh owner turns it on), the counters read
// the stats Amp published. A capture thread never stalls on a turn.
TEST_F(LivePathsTest, ACallsSendAndCountersNeverWaitForTheLane) {
  auto& runtime = *harness_->runtime_a;
  runtime.PublishLinkState();
  auto call = ReadyCall("call-lane-held");
  bool sent = false;
  EXPECT_TRUE(test::AnswersWhileTheLaneIsHeld(
      runtime, [&] { return static_cast<bool>(call.set->Send(LiveTestFrame(0, 1))); }, sent))
      << "Send waited for the lane's turn";
  EXPECT_TRUE(sent);
  bool available = false;
  EXPECT_TRUE(test::AnswersWhileTheLaneIsHeld(
      runtime, [&] { return call.set->Counters().available; }, available))
      << "Counters waited for the lane's turn";
  EXPECT_TRUE(available);
  auto answer = b_->Get("call-lane-held");
  harness_->PumpUntil([&] { return answer.log->Frames() == 1; });
  EXPECT_EQ(answer.log->Seqs(), std::vector<uint32_t>{1}) << "the frame posted while the lane was held went";
}

// A stopped service answers every call with a done at once (NotStarted), sends nothing, and its sets read Closed.
TEST_F(LivePathsTest, AfterStopEveryCallIsAnsweredAndNothingIsSent) {
  auto call = ReadyCall("call-stopped");
  const auto link = call.set->State().active_link;
  a_->paths->Stop();
  EXPECT_TRUE(a_->paths->Stopped());
  EXPECT_EQ(a_->paths->SetCount(), 0u);
  EXPECT_EQ(call.log->gone.load(), 0) << "a stop is the owner's: no event";
  std::vector<LivePathErr> errs;
  const auto record = [&](LivePathRoe r) { errs.push_back(r ? LivePathErr::Ok : r.error().GetCode()); };
  call.set->MigrateTo(link, record);
  call.set->MigrateTo(LivePathSpec{}, 1s, record);
  call.set->AddStandby(link, record);
  call.set->AddStandby(LivePathSpec{}, 1s, record);
  call.set->OpenMedia(record);
  EXPECT_EQ(errs, std::vector<LivePathErr>(5, LivePathErr::NotStarted)) << "answered at once, on the caller";
  EXPECT_EQ(call.set->Send(LiveTestFrame(0, 1)).error().GetCode(), LivePathErr::NotStarted);
  EXPECT_EQ(call.set->State().phase, LivePathState::Phase::Closed);
  (void)a_->paths->Open("b", {}, LivePathSetOptions{.tag = "call-late"}, 1s, {}, record);
  harness_->PumpBoth();
  ASSERT_EQ(errs.size(), 6u);
  EXPECT_EQ(errs.back(), LivePathErr::NotStarted);
  EXPECT_FALSE(a_->paths->Serve([](std::shared_ptr<LivePathSet>, const std::string&, const std::vector<uint8_t>&) {}));
}

// Every callback the mesh takes is answered exactly once (v11.4.1): calls still queued on the lane when the service
// stops answer NotStarted at the stop — before, they waited for a lane that a stopping runtime may never drive again —
// and the lane, when it runs them, answers nothing more.
TEST_F(LivePathsTest, CallsQueuedOnTheLaneWhenTheServiceStopsAreAnsweredOnceByTheStop) {
  auto call = ReadyCall("call-queued");
  const auto link = call.set->State().active_link;
  std::vector<LivePathErr> errs;
  const auto record = [&](LivePathRoe r) { errs.push_back(r ? LivePathErr::Ok : r.error().GetCode()); };
  call.set->MigrateTo(link, record);
  call.set->AddStandby(LivePathSpec{}, 1s, record);
  (void)a_->paths->Open("b", {}, LivePathSetOptions{}, 1s, {}, record); // no tag: BadRequest, answered on the lane
  EXPECT_TRUE(errs.empty()) << "posted: they wait for the lane";
  a_->paths->Stop();
  EXPECT_EQ(errs, std::vector<LivePathErr>(3, LivePathErr::NotStarted)) << "the stop answered them";
  for (int i = 0; i < 20; ++i) {
    harness_->PumpBoth();
  }
  EXPECT_EQ(errs.size(), 3u) << "never answered twice";
}

// Call, frame, close — five times over; nothing is left behind.
TEST_F(LivePathsTest, OpenSendCloseCyclesLeaveNothingBehind) {
  for (int cycle = 0; cycle < 5; ++cycle) {
    const std::string tag = "call-cycle-" + std::to_string(cycle);
    auto call = ReadyCall(tag);
    ASSERT_TRUE(call.set->Send(LiveTestFrame(0, 1))) << cycle;
    harness_->PumpUntil([&] { return b_->Get(tag).log->Frames() == 1; });
    call.set->Close(false);
    b_->Get(tag).set->Close(false);
    harness_->PumpBoth();
    EXPECT_EQ(a_->paths->SetCount(), 0u) << cycle;
    EXPECT_EQ(b_->paths->SetCount(), 0u) << cycle;
  }
}

// Relay-only holds at the open: with only a direct link to the peer, a relay-only set does not open.
TEST_F(LivePathsTest, ARelayOnlySetNeverOpensOnADirectLink) {
  ReadyCall("call-direct-first"); // a direct link is up
  LivePathSpec spec;
  spec.relay_only = true;
  auto call = a_->Place("b", "call-relay-only", true, spec);
  harness_->PumpUntil([&] { return call.log->open_err.load() != LivePathErr::Ok; });
  EXPECT_EQ(call.log->open_err.load(), LivePathErr::Unreachable);
  EXPECT_FALSE(call.log->control_open.load());
  EXPECT_EQ(call.set->State().phase, LivePathState::Phase::Closed) << "the set is gone";
}

// A set refuses what it cannot do yet, and says why.
TEST_F(LivePathsTest, ASetSaysWhyItCannotMoveYet) {
  auto call = ReadyCall("call-refusals");
  std::atomic<int> answered{0};
  std::atomic<LivePathErr> same{LivePathErr::Ok};
  call.set->MigrateTo(call.set->State().active_link, [&](LivePathRoe r) {
    same = r ? LivePathErr::Ok : r.error().GetCode();
    ++answered;
  });
  std::atomic<LivePathErr> nowhere{LivePathErr::Ok};
  call.set->MigrateTo(pp::amp::LinkHandle{}, [&](LivePathRoe r) {
    nowhere = r ? LivePathErr::Ok : r.error().GetCode();
    ++answered;
  });
  harness_->PumpUntil([&] { return answered.load() == 2; });
  EXPECT_EQ(same.load(), LivePathErr::AlreadyOnLink);
  EXPECT_EQ(nowhere.load(), LivePathErr::Unreachable);
  const auto junk = call.set->Send({0x00});
  ASSERT_FALSE(junk) << "not a media frame";
  EXPECT_EQ(junk.error().GetCode(), LivePathErr::BadRequest);
}

} // namespace
} // namespace pp::mesh
