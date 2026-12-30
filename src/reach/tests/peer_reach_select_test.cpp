// Choosing peers for a job from the reach record (docs/PEER_REACH.md § 5).
#include "mesh/reach/PeerReachSelect.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

constexpr int64_t kNow = 10'000'000;

ReachCandidate Unknown(const std::string& id) {
  return {id, false, {}};
}

ReachCandidate Connected(const std::string& id) {
  return {id, true, {}};
}

ReachCandidate Live(const std::string& id, const int64_t last_ok_ms) {
  ReachCandidate c{id, false, {}};
  c.facts.state = PeerReachState::Live;
  c.facts.last_ok_ms = last_ok_ms;
  return c;
}

ReachCandidate Down(const std::string& id, const int64_t retry_at_ms,
                    const PeerReachFailure failure = PeerReachFailure::NoAnswer) {
  ReachCandidate c{id, false, {}};
  c.facts.state = PeerReachState::Down;
  c.facts.retry_at_ms = retry_at_ms;
  c.facts.last_failure = failure;
  return c;
}

using Ids = std::vector<std::string>;

// A dial at a proved address went unanswered `ago_ms` before kNow while nobody outside was heard.
ReachCandidate Unanswered(ReachCandidate c, const int64_t ago_ms) {
  c.facts.unanswered_at_ms = kNow - ago_ms;
  return c;
}

TEST(PeerReachSelectTest, LiveFirstLatestSuccessFirstThenTheRestInPolicyOrder) {
  const auto pick = SelectForRole({Unknown("u1"), Live("old", 100), Unknown("u2"), Live("new", 900)}, kNow,
                                  /*live_target=*/2, /*max_cold=*/4);
  EXPECT_EQ(pick.cold, (Ids{"new", "old", "u1", "u2"}));
  EXPECT_TRUE(pick.connected.empty());
  EXPECT_TRUE(pick.down.empty());
}

TEST(PeerReachSelectTest, APeerHeldDownIsNotDialedUntilItsRetryTime) {
  const auto held = SelectForRole({Down("gone", kNow + 1), Unknown("u")}, kNow, 2, 3);
  EXPECT_EQ(held.cold, (Ids{"u"}));
  EXPECT_EQ(held.down, (Ids{"gone"}));
  const auto due = SelectForRole({Down("gone", kNow), Unknown("u")}, kNow, 2, 3);
  EXPECT_EQ(due.cold, (Ids{"gone", "u"})) << "past its retry time it is tried again, in policy order";
  EXPECT_TRUE(due.down.empty());
}

// The DHT's table lets a held-down peer go at a second failure in a row a minute or more after the first
// (docs/DHT.md § 4.2); past its retry time it is neither held nor gone.
TEST(PeerReachSelectTest, APeerIsGoneWhenHeldDownAtItsSecondFailureInARow) {
  ReachCandidate once = Down("x", kNow + 1);
  once.facts.fails_in_row = 1;
  once.facts.down_since_ms = kNow - kReachGoneSpanMs;
  once.facts.last_fail_ms = once.facts.down_since_ms;
  EXPECT_TRUE(ReachHeldDown(once.facts, kNow));
  EXPECT_FALSE(ReachGone(once.facts, kNow)) << "one failure: passed over, kept";
  ReachCandidate twice = once;
  twice.facts.fails_in_row = 2;
  twice.facts.last_fail_ms = kNow;
  EXPECT_TRUE(ReachGone(twice.facts, kNow));
  EXPECT_FALSE(ReachGone(twice.facts, kNow + 1)) << "past its retry time: dialled again";
}

// Gone needs the row's last failure a minute after its first: 59.999 s is not enough, 60 s is.
TEST(PeerReachSelectTest, APeerIsGoneOnlyWhenItsFailuresSpanAMinute) {
  EXPECT_EQ(kReachGoneSpanMs, 60'000);
  ReachCandidate x = Down("x", kNow + 1);
  x.facts.fails_in_row = 2;
  x.facts.down_since_ms = kNow - 60'000;
  x.facts.last_fail_ms = kNow - 1;
  EXPECT_FALSE(ReachGone(x.facts, kNow)) << "59.999 s apart";
  x.facts.last_fail_ms = kNow;
  EXPECT_TRUE(ReachGone(x.facts, kNow)) << "60 s apart";
  x.facts.fails_in_row = 5;
  x.facts.last_fail_ms = kNow - 1;
  EXPECT_FALSE(ReachGone(x.facts, kNow)) << "however many failures within the minute";
}

// WireDhtReach reads each answer from the facts at the record's clock.
TEST(PeerReachSelectTest, TheDhtsLivenessIsWiredFromTheFacts) {
  ReachCandidate x = Down("x", kNow + 1);
  x.facts.fails_in_row = 1;
  x.facts.failed_at = {"/ip4/203.0.113.9/udp/4001/adp/2/p2p/x"};
  int64_t now = kNow;
  AmpDhtProtocolConfig config;
  WireDhtReach(
      config, [&x](const std::string& peer_id) { return peer_id == "x" ? x.facts : PeerReachFacts{}; },
      [&now] { return now; });
  EXPECT_TRUE(config.reach_held_down("x"));
  EXPECT_FALSE(config.reach_held_down("y"));
  EXPECT_FALSE(config.reach_gone("x"));
  EXPECT_EQ(config.reach_mark("x").fails_in_row, 1);
  EXPECT_EQ(config.reach_mark("x").failed_at, x.facts.failed_at);
  x.facts.fails_in_row = 2;
  EXPECT_FALSE(config.reach_gone("x")) << "both failures at once";
  x.facts.down_since_ms = kNow - kReachGoneSpanMs;
  x.facts.last_fail_ms = kNow;
  EXPECT_TRUE(config.reach_gone("x"));
  now = kNow + 1;
  EXPECT_FALSE(config.reach_held_down("x"));
  EXPECT_FALSE(config.reach_gone("x"));
}

TEST(PeerReachSelectTest, ColdDialsAreCappedAndNoneOnceConnectedMeetTheTarget) {
  const auto capped = SelectForRole({Unknown("a"), Unknown("b"), Unknown("c"), Unknown("d")}, kNow,
                                    kRendezvousLiveTarget, kReachMaxColdDialsPerRound);
  EXPECT_EQ(capped.cold, (Ids{"a", "b", "c"}));
  const auto met = SelectForRole({Connected("a"), Unknown("b"), Connected("c")}, kNow, 2, 3);
  EXPECT_EQ(met.connected, (Ids{"a", "c"}));
  EXPECT_TRUE(met.cold.empty());
}

TEST(PeerReachSelectTest, AConnectedPeerCountsWhateverTheRecordSays) {
  ReachCandidate c = Down("x", kNow + 60'000);
  c.connected = true;
  const auto pick = SelectForRole({c}, kNow, 2, 3);
  EXPECT_EQ(pick.connected, (Ids{"x"}));
  EXPECT_TRUE(pick.down.empty());
}

TEST(PeerReachSelectTest, TheMustDialRelayLeadsUnlessHeldDown) {
  const auto pick =
      SelectForRole({Connected("a"), Connected("b"), Live("r", 5), Unknown("sticky")}, kNow, 2, 3, "sticky");
  EXPECT_EQ(pick.cold, (Ids{"sticky"})) << "dialed although the target is met";
  const auto first = SelectForRole({Live("r", 5), Unknown("sticky")}, kNow, 2, 3, "sticky");
  EXPECT_EQ(first.cold, (Ids{"sticky", "r"}));
  const auto held = SelectForRole({Down("sticky", kNow + 1), Unknown("u")}, kNow, 2, 3, "sticky");
  EXPECT_EQ(held.cold, (Ids{"u"}));
  EXPECT_EQ(held.down, (Ids{"sticky"}));
}

TEST(PeerReachSelectTest, AParkNeedsTheTargetOrEveryUsableRelay) {
  EXPECT_EQ(SeedParkNeeds(5), kRendezvousLiveTarget);
  EXPECT_EQ(SeedParkNeeds(1), 1u);
  EXPECT_EQ(SeedParkNeeds(0), 0u) << "every relay held down: nothing to wait for";
}

TEST(PeerReachSelectTest, OnlyAMissThatMayPassIsRedialed) {
  EXPECT_TRUE(SeedMissMayPass({}, kNow)) << "the record has nothing against it";
  EXPECT_FALSE(SeedMissMayPass(Down("s", kNow + 300'000).facts, kNow)) << "no answer to a whole dial";
  EXPECT_TRUE(SeedMissMayPass(Down("s", kNow + 60'000, PeerReachFailure::Refused).facts, kNow)) << "up, busy";
}

// A job the app drives (directory, DHT): up first, then latest successes, never a peer held down.
TEST(PeerReachSelectTest, AJobGetsUpPeersThenRecentSuccessesWithinItsCap) {
  const auto picked = ChooseForJob(
      {Unknown("u1"), Down("gone", kNow + 1), Live("old", 1), Connected("up"), Live("new", 9), Unknown("u2")}, kNow, 4);
  EXPECT_EQ(picked, (Ids{"up", "new", "old", "u1"}));
  EXPECT_TRUE(ChooseForJob({Down("gone", kNow + 1)}, kNow, 3).empty()) << "nothing worth asking";
}

// A room with no way out: its node is listed after three relays that do not answer, and none is held down (nobody
// outside was heard). The first round dials the three; the second reaches the fourth (docs/PEER_REACH.md § 5).
TEST(PeerReachSelectTest, TheSecondRoundReachesAPeerBehindThreeUnanswered) {
  const auto first = SelectForRole({Unknown("d1"), Unknown("d2"), Unknown("d3"), Unknown("node")}, kNow, 2,
                                   kReachMaxColdDialsPerRound);
  EXPECT_EQ(first.cold, (Ids{"d1", "d2", "d3"}));
  const auto second = SelectForRole({Unanswered(Unknown("d1"), 1'000), Unanswered(Unknown("d2"), 1'000),
                                     Unanswered(Unknown("d3"), 1'000), Unknown("node")},
                                    kNow, 2, kReachMaxColdDialsPerRound);
  EXPECT_EQ(second.cold, (Ids{"node", "d1", "d2"})) << "the unanswered ones go last, still dialled within the cap";
  EXPECT_TRUE(second.down.empty()) << "an order, never a hold";
}

TEST(PeerReachSelectTest, ALivePeerUnansweredLatelyGoesAfterTheRest) {
  const auto pick = SelectForRole({Unanswered(Live("was", 900), 1'000), Unknown("u"), Live("ok", 100)}, kNow, 2, 3);
  EXPECT_EQ(pick.cold, (Ids{"ok", "u", "was"}));
}

TEST(PeerReachSelectTest, WhenEveryCandidateWasUnansweredTheOrderIsAsWithout) {
  const auto pick = SelectForRole({Unanswered(Unknown("u1"), 10), Unanswered(Live("old", 100), 20),
                                   Unanswered(Unknown("u2"), 30), Unanswered(Live("new", 900), 40)},
                                  kNow, 2, 4);
  EXPECT_EQ(pick.cold, (Ids{"new", "old", "u1", "u2"}));
}

TEST(PeerReachSelectTest, AnUnansweredMustDialRelayStillLeads) {
  const auto pick = SelectForRole({Unknown("u"), Unanswered(Unknown("sticky"), 1'000)}, kNow, 2, 3, "sticky");
  EXPECT_EQ(pick.cold, (Ids{"sticky", "u"}));
}

TEST(PeerReachSelectTest, OnlyAnUnansweredDialYoungerThanTheAgeOrders) {
  const auto order = [](const int64_t unanswered_at_ms) {
    ReachCandidate c = Unknown("x");
    c.facts.unanswered_at_ms = unanswered_at_ms;
    return SelectForRole({c, Unknown("u")}, kNow, 2, 3).cold;
  };
  EXPECT_EQ(order(kNow - kReachUnansweredLatelyMs + 1), (Ids{"u", "x"})) << "just inside the age";
  EXPECT_EQ(order(kNow), (Ids{"u", "x"})) << "now";
  EXPECT_EQ(order(kNow - kReachUnansweredLatelyMs), (Ids{"x", "u"})) << "as old as the age: nothing";
  EXPECT_EQ(order(0), (Ids{"x", "u"})) << "0 is none";
  {
    // Early on the clock 0 is still none: beside a candidate whose time says nothing either (later than now), the
    // policy's order stands.
    ReachCandidate zero = Unknown("x");
    ReachCandidate later = Unknown("u");
    later.facts.unanswered_at_ms = 1'001;
    EXPECT_EQ(SelectForRole({zero, later}, 1'000, 2, 3).cold, (Ids{"x", "u"})) << "0 is none, early on the clock too";
  }
  EXPECT_EQ(order(kNow + 1), (Ids{"x", "u"})) << "later than now: nothing";
  EXPECT_EQ(order(std::numeric_limits<int64_t>::max()), (Ids{"x", "u"})) << "the type's most: nothing";
  EXPECT_EQ(kReachUnansweredLatelyMs, PeerReachRecord::kRetryFirstMs)
      << "no longer than a counted failure's first hold";
}

TEST(PeerReachSelectTest, AJobAsksPeersUnansweredLatelyLast) {
  EXPECT_EQ(ChooseForJob({Unanswered(Unknown("q1"), 1'000), Unknown("q2"), Connected("c")}, kNow, 3),
            (Ids{"c", "q2", "q1"}));
}

} // namespace
} // namespace pp::mesh
