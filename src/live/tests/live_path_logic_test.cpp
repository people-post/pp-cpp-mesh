// The live paths' wire and decisions. The path messages are pinned byte for byte as the call layer's coordinator
// writes them (pinned there too): a call between an app on that coordinator and one on the mesh's live paths moves its
// paths only while these stay equal. The decisions are the call layer's, with their tests.
#include "common/LogText.h"
#include "mesh/live/LivePathLogic.h"
#include "mesh/live/LivePathMessages.h"

#include <gtest/gtest.h>

#include <string>
#include <tuple>

namespace pp::mesh {
namespace {

// ---- golden: the path messages as the call layer sends them
// ----------------------------------------------------------

TEST(LivePathMessagesTest, EachPathMessageIsPinnedAsTheCallLayerWritesIt) {
  EXPECT_EQ(EncodeLivePathHeartbeat(true), R"({"v":1,"type":"hb","active":true})");
  EXPECT_EQ(EncodeLivePathHeartbeat(false), R"({"v":1,"type":"hb"})");
  EXPECT_EQ(EncodeLivePathMigrate("call:pin", 3, 7, /*standby_only=*/false),
            R"({"v":1,"type":"migrate","call_id":"call:pin","media_epoch":3,"path_gen":7})");
  EXPECT_EQ(EncodeLivePathMigrate("call:pin", 4294967295u, 4294967295u, false),
            R"({"v":1,"type":"migrate","call_id":"call:pin","media_epoch":4294967295,"path_gen":4294967295})");
  EXPECT_EQ(EncodeLivePathMigrate("call:pin", 3, 8, /*standby_only=*/true),
            R"({"v":1,"type":"path_add","call_id":"call:pin","media_epoch":3,"path_gen":8})");
  EXPECT_EQ(EncodeLivePathMigrateAck(true, 7), R"({"v":1,"type":"migrate_ack","ok":true,"path_gen":7})");
  EXPECT_EQ(EncodeLivePathMigrateAck(false, 7, "no link"),
            R"({"v":1,"type":"migrate_ack","ok":false,"path_gen":7,"error":"no link"})");
  EXPECT_EQ(EncodeLivePathRelease(false, 4), R"({"v":1,"type":"path_release","path_gen":4})");
  EXPECT_EQ(EncodeLivePathRelease(true, 4), R"({"v":1,"type":"path_release_ack","path_gen":4})");
  EXPECT_EQ(EncodeLivePathBye(), R"({"v":1,"type":"bye"})");
}

// What the call layer sends decodes here as it meant it (the reverse direction of the same wire).
TEST(LivePathMessagesTest, TheCallLayersMessagesDecodeAsItMeantThem) {
  for (const auto& [json, type, gen] :
       {std::tuple{R"({"v":1,"type":"migrate","call_id":"call:pin","media_epoch":3,"path_gen":7})",
                   LivePathMessageType::Migrate, 7u},
        std::tuple{R"({"v":1,"type":"path_add","call_id":"call:pin","media_epoch":3,"path_gen":8})",
                   LivePathMessageType::PathAdd, 8u}}) {
    const auto in = DecodeLivePathMessage(json);
    ASSERT_TRUE(in);
    EXPECT_EQ(in->type, type);
    EXPECT_EQ(in->call_id, "call:pin");
    EXPECT_EQ(in->media_epoch, 3u);
    EXPECT_EQ(in->path_gen, gen);
  }
  const auto refused = DecodeLivePathMessage(R"({"v":1,"type":"migrate_ack","ok":false,"path_gen":7,"error":"busy"})");
  ASSERT_TRUE(refused);
  EXPECT_EQ(refused->type, LivePathMessageType::MigrateAck);
  EXPECT_FALSE(refused->ok);
  EXPECT_EQ(refused->path_gen, 7u);
  EXPECT_EQ(refused->error, "busy");
  EXPECT_TRUE(DecodeLivePathMessage(R"({"v":1,"type":"migrate_ack","ok":true,"path_gen":7})")->ok);
  EXPECT_EQ(DecodeLivePathMessage(R"({"v":1,"type":"path_release","path_gen":4})")->type,
            LivePathMessageType::PathRelease);
  EXPECT_EQ(DecodeLivePathMessage(R"({"v":1,"type":"path_release_ack","path_gen":4})")->path_gen, 4u);
  const auto hb = DecodeLivePathMessage(R"({"v":1,"type":"hb","active":true})");
  EXPECT_EQ(hb->type, LivePathMessageType::Heartbeat);
  EXPECT_TRUE(hb->active);
  EXPECT_FALSE(DecodeLivePathMessage(R"({"v":1,"type":"hb"})")->active);
  EXPECT_EQ(DecodeLivePathMessage(R"({"type":"migrate","call_id":"c"})")->media_epoch, 0u) << "absent: 0";
}

// A refusal's text is the peer's words, and it reaches a log line ("migrate abandoned ... reason=") and the failure the
// caller gets: decoded as one safe line, line breaks and bidirectional marks a space, capped.
TEST(LivePathMessagesTest, APeersRefusalTextIsDecodedAsOneSafeLine) {
  const auto forged = DecodeLivePathMessage(
      R"({"v":1,"type":"migrate_ack","ok":false,"path_gen":7,"error":"busy\nINFO forged\u202ex"})");
  ASSERT_TRUE(forged);
  EXPECT_EQ(forged->error, "busy INFO forged x");
  const auto long_text = DecodeLivePathMessage(R"({"v":1,"type":"migrate_ack","ok":false,"path_gen":7,"error":")" +
                                               std::string(1000, 'a') + R"("})");
  ASSERT_TRUE(long_text);
  EXPECT_EQ(long_text->error, std::string(pp::logging::kLogOutsideTextBytes, 'a') + "...");
}

// The call's own messages are no path messages: they pass up unread; what is not JSON is nobody's.
TEST(LivePathMessagesTest, TheCallsOwnMessagesPassUpAndJunkIsDropped) {
  for (const char* json : {R"({"v":1,"type":"hello","call_id":"c","media_epoch":3,"role":"offerer"})",
                           R"({"v":1,"type":"hello_ack","ok":false,"error":"busy"})", R"({"v":1,"type":"bye"})",
                           R"({"type":"later"})", R"({"v":2})"}) {
    const auto in = DecodeLivePathMessage(json);
    ASSERT_TRUE(in) << json;
    EXPECT_EQ(in->type, LivePathMessageType::Other) << json;
  }
  EXPECT_FALSE(DecodeLivePathMessage("not json"));
  EXPECT_FALSE(DecodeLivePathMessage("[1,2]"));
}

// ---- the decisions (the call layer's tests)
// --------------------------------------------------------------------------

TEST(LiveSeqWindowTest, DropsDuplicatesAcrossReorderingAndRestarts) {
  LiveSeqWindow window;
  EXPECT_TRUE(window.Accept(10));
  EXPECT_FALSE(window.Accept(10)) << "the same frame over the other path";
  EXPECT_TRUE(window.Accept(12));
  EXPECT_TRUE(window.Accept(11)) << "late but new";
  EXPECT_FALSE(window.Accept(11));
  EXPECT_TRUE(window.Accept(12 + LiveSeqWindow::kWindow + 5)) << "a jump ahead";
  EXPECT_TRUE(window.Accept(3)) << "far behind: the sender restarted, re-anchored";
  EXPECT_FALSE(window.Accept(3));
  EXPECT_TRUE(window.Accept(4));
}

TEST(LiveFailoverTest, ASilentPathWithNoStandbyIsLost) {
  LiveFailoverInput in;
  in.peer_heartbeats = true;
  in.active_silence_ms = kLivePathActiveSilenceLostMs - 1;
  EXPECT_FALSE(ShouldEnterPathLost(in));
  in.active_silence_ms = kLivePathActiveSilenceLostMs;
  EXPECT_TRUE(ShouldEnterPathLost(in));
  in.peer_heartbeats = false;
  EXPECT_FALSE(ShouldEnterPathLost(in)) << "a peer never heard heartbeating: silence proves nothing";
  in.active_link_lost = true;
  EXPECT_TRUE(ShouldEnterPathLost(in)) << "a lost link is lost";
  in = LiveFailoverInput{};
  in.peer_heartbeats = true;
  in.active_silence_ms = kLivePathActiveSilenceLostMs;
  in.since_failover_ms = kLivePathFailoverHoldDownMs - 1;
  EXPECT_FALSE(ShouldEnterPathLost(in)) << "just failed over: the peer is still moving";
}

TEST(LiveFailoverTest, SwitchesOnlyToALiveStandbyForALostOrSilentActive) {
  LiveFailoverInput in;
  in.have_standby = true;
  in.standby_link_alive = true;
  in.peer_heartbeats = true;
  in.active_silence_ms = kLivePathActiveSilenceFailoverMs - 1;
  EXPECT_FALSE(ShouldFailOverToStandby(in));
  in.active_silence_ms = kLivePathActiveSilenceFailoverMs;
  EXPECT_TRUE(ShouldFailOverToStandby(in));
  EXPECT_FALSE(ShouldEnterPathLost(in)) << "a failover, not a loss";
  in.standby_link_alive = false;
  EXPECT_FALSE(ShouldFailOverToStandby(in)) << "never onto a dead standby";
  in.standby_link_alive = true;
  in.standby_silence_ms = kLivePathStandbyStaleMs;
  EXPECT_FALSE(ShouldFailOverToStandby(in)) << "never onto a stale standby";
  in.standby_silence_ms = 0;
  in.active_silence_ms = 0;
  in.active_link_lost = true;
  EXPECT_TRUE(ShouldFailOverToStandby(in));
}

TEST(LiveFailoverTest, AnAwaitedWordHoldsOffTheSilenceRules) {
  LiveFailoverInput in;
  in.have_standby = true;
  in.standby_link_alive = true;
  in.peer_heartbeats = true;
  in.active_silence_ms = kLivePathActiveSilenceLostMs;
  in.awaiting_bye = true;
  EXPECT_FALSE(ShouldFailOverToStandby(in));
  in.have_standby = false;
  EXPECT_FALSE(ShouldEnterPathLost(in));
  in.active_link_lost = true;
  EXPECT_TRUE(ShouldEnterPathLost(in)) << "a lost link still decides";
}

TEST(LiveActiveCloseTest, AnUnannouncedCloseIsALostPathNeverAHangUp) {
  LiveActiveCloseInput in;
  in.media = true;
  in.remote_close = true;
  in.control_open = true;
  EXPECT_EQ(DecideLiveActiveClose(in), LiveActiveCloseAction::AwaitControl) << "its word may follow";
  in.control_open = false;
  EXPECT_EQ(DecideLiveActiveClose(in), LiveActiveCloseAction::PathLost);
  in.standby_alive = true;
  EXPECT_EQ(DecideLiveActiveClose(in), LiveActiveCloseAction::FailOverToStandby);
  in.retiring_alive = true;
  EXPECT_EQ(DecideLiveActiveClose(in), LiveActiveCloseAction::FallBackToRetiring) << "the path it just left first";
  in.media = false;
  in.control_open = true;
  EXPECT_EQ(DecideLiveActiveClose(in), LiveActiveCloseAction::FallBackToRetiring) << "control's close: no wait";
}

TEST(LiveChannelCloseTest, TheClosedChannelsPathDecidesFirst) {
  LiveChannelCloseInput in;
  in.placeholder = true;
  EXPECT_EQ(RouteLiveChannelClose(in), LiveChannelCloseAction::DropPlaceholder);
  in.placeholder = false;
  in.ready = true;
  in.slot = LivePathSlot::Candidate;
  EXPECT_EQ(RouteLiveChannelClose(in), LiveChannelCloseAction::AbandonCandidate);
  in.slot = LivePathSlot::Retiring;
  EXPECT_EQ(RouteLiveChannelClose(in), LiveChannelCloseAction::DropRetiring);
  in.slot = LivePathSlot::Standby;
  EXPECT_EQ(RouteLiveChannelClose(in), LiveChannelCloseAction::DropStandby);
  in.slot = LivePathSlot::Active;
  EXPECT_EQ(RouteLiveChannelClose(in), LiveChannelCloseAction::ActivePathClosed);
  in.remote_terminal = true;
  EXPECT_EQ(RouteLiveChannelClose(in), LiveChannelCloseAction::ActivePathClosed) << "a lost path, never the call's end";
}

TEST(LiveChannelCloseTest, ASetNotReadyGoesOnAnyCloseAndSaysWhenThePeerClosedIt) {
  LiveChannelCloseInput in;
  in.ready = false;
  EXPECT_EQ(RouteLiveChannelClose(in), LiveChannelCloseAction::TearDown);
  in.remote_terminal = true;
  EXPECT_EQ(RouteLiveChannelClose(in), LiveChannelCloseAction::TearDownByPeer);
}

TEST(LiveRetiringTest, ThePathASetLeft) {
  LiveRetiringInput in;
  in.drove_switch = true;
  in.can_send = true;
  in.since_switch_ms = kLivePathRetireAfterSwitchMs - 1;
  in.rx_since_switch = true;
  EXPECT_EQ(DecideLiveRetiring(in), LiveRetiringAction::Keep);
  in.since_switch_ms = kLivePathRetireAfterSwitchMs;
  EXPECT_EQ(DecideLiveRetiring(in), LiveRetiringAction::SendRelease);
  in.rx_since_switch = false;
  EXPECT_EQ(DecideLiveRetiring(in), LiveRetiringAction::Keep) << "no media on the new path yet";
  in.since_switch_ms = kLivePathRetireAtMostMs;
  EXPECT_EQ(DecideLiveRetiring(in), LiveRetiringAction::SendRelease) << "a muted peer";
  in.release_sent = true;
  EXPECT_EQ(DecideLiveRetiring(in), LiveRetiringAction::Keep);
  in.drove_switch = false;
  in.release_sent = false;
  EXPECT_EQ(DecideLiveRetiring(in), LiveRetiringAction::Keep) << "the driver releases, the other end answers";
  in.since_switch_ms = kLivePathRetireAbandonMs;
  EXPECT_EQ(DecideLiveRetiring(in), LiveRetiringAction::Drop);
  in.since_switch_ms = 0;
  in.link_lost = true;
  EXPECT_EQ(DecideLiveRetiring(in), LiveRetiringAction::Drop);
}

TEST(LivePathGlareTest, TheOffererWinsThenThePeerIdOrderAndExactlyOneSideWins) {
  EXPECT_TRUE(LocalWinsLivePathGlare(true, false, "QmA", "QmB"));
  EXPECT_FALSE(LocalWinsLivePathGlare(false, true, "QmB", "QmA"));
  for (const bool offerer : {true, false}) {
    EXPECT_NE(LocalWinsLivePathGlare(offerer, offerer, "QmA", "QmB"),
              LocalWinsLivePathGlare(offerer, offerer, "QmB", "QmA"))
        << "equal roles: exactly one wins";
  }
  EXPECT_FALSE(LocalWinsLivePathGlare(true, true, "", "QmB")) << "without both PeerIds nobody claims a win";
}

} // namespace
} // namespace pp::mesh
