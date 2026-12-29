#include "mesh/l4/circuit/CircuitHopAttemptBudget.h"
#include "mesh/l4/circuit/CircuitRelayRefusals.h"

#include <gtest/gtest.h>

#include <string>
#include <unordered_set>
#include <vector>

TEST(CircuitHopAttemptBudgetTest, OrderStickyThenConnectedThenRest) {
  const std::vector<std::string> in = {"a", "b", "c", "d"};
  const std::unordered_set<std::string> connected = {"c", "d"};
  const auto out =
      pp::mesh::OrderCircuitRelayAttempts(in, "b", [&](const std::string& key) { return connected.count(key) > 0; });
  ASSERT_EQ(out.size(), 4u);
  EXPECT_EQ(out[0], "b");
  EXPECT_EQ(out[1], "c");
  EXPECT_EQ(out[2], "d");
  EXPECT_EQ(out[3], "a");
}

TEST(CircuitHopAttemptBudgetTest, OrderWithoutStickyKeepsConnectedFirst) {
  const std::vector<std::string> in = {"a", "b", "c"};
  const auto out = pp::mesh::OrderCircuitRelayAttempts(in, "", [](const std::string& key) { return key == "c"; });
  ASSERT_EQ(out.size(), 3u);
  EXPECT_EQ(out[0], "c");
  EXPECT_EQ(out[1], "a");
  EXPECT_EQ(out[2], "b");
}

TEST(CircuitHopAttemptBudgetTest, AdvertisedRelaysGoFirstInTheTargetsOrder) {
  // H013: the target is parked on c and a (in that order); the dialer ranked a, b, c, d.
  const std::vector<std::string> ranked{"a", "b", "c", "d"};
  EXPECT_EQ(pp::mesh::PutAdvertisedRelaysFirst(ranked, {"c", "a"}), (std::vector<std::string>{"c", "a", "b", "d"}));
  EXPECT_EQ(pp::mesh::PutAdvertisedRelaysFirst(ranked, {"x", "d"}), (std::vector<std::string>{"d", "a", "b", "c"}))
      << "an advertised relay the dialer cannot dial is not added";
  EXPECT_EQ(pp::mesh::PutAdvertisedRelaysFirst(ranked, {}), ranked);
  EXPECT_TRUE(pp::mesh::IsAdvertisedRelay({"c", "a"}, "a"));
  EXPECT_FALSE(pp::mesh::IsAdvertisedRelay({"c", "a"}, "b"));
}

// docs/DHT.md § 8.4, Lower: the DHT helper that found the target goes after the other relays of its band (the
// advertised ones, then the rest), and that is all: every relay stays, the others keep their order.
TEST(CircuitHopAttemptBudgetTest, ARelayLastInItsBandMovesWithinItAndIsNeverDropped) {
  // As PutAdvertisedRelaysFirst left it: the target named c and a; b and d are the dialer's own.
  const std::vector<std::string> walk{"c", "a", "b", "d"};
  const std::vector<std::string> advertised{"c", "a"};
  EXPECT_EQ(pp::mesh::PutRelayLastInBand(walk, advertised, "c"), (std::vector<std::string>{"a", "c", "b", "d"}))
      << "an advertised one: last of the advertised, still before the rest";
  EXPECT_EQ(pp::mesh::PutRelayLastInBand(walk, advertised, "b"), (std::vector<std::string>{"c", "a", "d", "b"}))
      << "one of the rest: last of all";
  EXPECT_EQ(pp::mesh::PutRelayLastInBand(walk, advertised, "d"), walk) << "already last of its band";
  EXPECT_EQ(pp::mesh::PutRelayLastInBand(walk, advertised, "x"), walk) << "not in the walk: nothing added";
  EXPECT_EQ(pp::mesh::PutRelayLastInBand(walk, advertised, ""), walk);
  EXPECT_EQ(pp::mesh::PutRelayLastInBand({"b", "d"}, {}, "b"), (std::vector<std::string>{"d", "b"}))
      << "nothing advertised: one band";
  EXPECT_EQ(pp::mesh::PutRelayLastInBand({"b"}, {}, "b"), (std::vector<std::string>{"b"})) << "the only relay stays";
}

TEST(CircuitHopAttemptBudgetTest, StartBridgeTimeoutClampsToEnvelope) {
  EXPECT_EQ(pp::mesh::CircuitStartBridgeTimeoutMs(10000, /*nested=*/false), pp::mesh::kCircuitStartBridgeBaseMs);
  EXPECT_EQ(pp::mesh::CircuitStartBridgeTimeoutMs(10000, /*nested=*/true), pp::mesh::kCircuitStartBridgeBaseMs);
  EXPECT_EQ(pp::mesh::CircuitStartBridgeTimeoutMs(5000, /*nested=*/true), 3000);
  // Last nested slice: spend remaining instead of returning 0 (was blocking 3rd try).
  EXPECT_EQ(pp::mesh::CircuitStartBridgeTimeoutMs(2500, /*nested=*/true), 2500);
  EXPECT_EQ(pp::mesh::CircuitStartBridgeTimeoutMs(1500, /*nested=*/false), 0);
  EXPECT_EQ(pp::mesh::CircuitStartBridgeTimeoutMs(1500, /*nested=*/true), 0);
}

TEST(CircuitHopAttemptBudgetTest, NestedEstablishClamps) {
  EXPECT_EQ(pp::mesh::CircuitNestedEstablishTimeoutMs(9000), pp::mesh::kCircuitNestedEstablishBaseMs);
  EXPECT_EQ(pp::mesh::CircuitNestedEstablishTimeoutMs(3000), 3000);
  EXPECT_EQ(pp::mesh::CircuitNestedEstablishTimeoutMs(1000), 0);
}

// A relay's terminal answer (or no ack in time) is a fast miss; a refusal or a broken link is not.
TEST(CircuitHopAttemptBudgetTest, FastFailErrors) {
  using pp::mesh::CircuitBridgeMissIsFastFail;
  using pp::mesh::CircuitTunnelErr;
  EXPECT_TRUE(CircuitBridgeMissIsFastFail(CircuitTunnelErr::TargetNotReserved));
  EXPECT_TRUE(CircuitBridgeMissIsFastFail(CircuitTunnelErr::TargetUnreachable));
  EXPECT_TRUE(CircuitBridgeMissIsFastFail(CircuitTunnelErr::RelayNoEndpoint));
  EXPECT_TRUE(CircuitBridgeMissIsFastFail(CircuitTunnelErr::Timeout)) << "the relay did not ack";
  EXPECT_FALSE(CircuitBridgeMissIsFastFail(CircuitTunnelErr::RelayBusy));
  EXPECT_FALSE(CircuitBridgeMissIsFastFail(CircuitTunnelErr::RelayLinkFailed));
  EXPECT_FALSE(CircuitBridgeMissIsFastFail(CircuitTunnelErr::Aborted));
}

TEST(CircuitHopAttemptBudgetTest, NotRegRetriesOnlyAnAdvertisedRelayOnce) {
  // H013: only a relay the target advertised is worth a second try, and only once.
  EXPECT_TRUE(pp::mesh::CircuitShouldRetrySameRelayOnNotReg(true, /*advertised=*/true, /*retried=*/false));
  EXPECT_FALSE(pp::mesh::CircuitShouldRetrySameRelayOnNotReg(true, true, /*retried=*/true));
  EXPECT_FALSE(pp::mesh::CircuitShouldRetrySameRelayOnNotReg(true, /*advertised=*/false, false))
      << "the target never said it was there: advance";
  EXPECT_FALSE(pp::mesh::CircuitShouldRetrySameRelayOnNotReg(false, true, false));
}

TEST(CircuitHopAttemptBudgetTest, StickyRetryOnceOnFastFail) {
  EXPECT_TRUE(pp::mesh::CircuitShouldRetryStickyOnce("seed", "seed", false, true, 1));
  EXPECT_FALSE(pp::mesh::CircuitShouldRetryStickyOnce("seed", "seed", true, true, 2));
  EXPECT_FALSE(pp::mesh::CircuitShouldRetryStickyOnce("other", "seed", false, true, 1));
  EXPECT_FALSE(pp::mesh::CircuitShouldRetryStickyOnce("seed", "seed", false, false, 1));
  EXPECT_FALSE(
      pp::mesh::CircuitShouldRetryStickyOnce("seed", "seed", false, true, pp::mesh::kCircuitMaxStartBridgeAttempts));
}

// A peer that refused a circuit goes behind the others until its hold ends or it serves a bridge — it is not dropped,
// so a relay that was only starting is still tried last.
TEST(CircuitRelayRefusalsTest, ARefusingRelayIsTriedLastUntilItsHoldEnds) {
  using pp::mesh::kCircuitRelayRefusedHoldMs;
  pp::mesh::CircuitRelayRefusals refusals;
  const int64_t t0 = 1'000'000;
  refusals.Note("phone", t0);
  const std::vector<std::string> order = {"phone", "relay-a", "relay-b"};
  EXPECT_EQ(refusals.Demote(order, t0 + 1), (std::vector<std::string>{"relay-a", "relay-b", "phone"}));
  EXPECT_TRUE(refusals.Refused("phone", t0 + 1));
  EXPECT_EQ(refusals.Demote({"phone"}, t0 + 1), std::vector<std::string>{"phone"}) << "not dropped";
  EXPECT_EQ(refusals.Demote(order, t0 + kCircuitRelayRefusedHoldMs), order) << "the hold ended";
  EXPECT_FALSE(refusals.Refused("phone", t0 + kCircuitRelayRefusedHoldMs));

  refusals.Note("relay-a", t0);
  refusals.Clear("relay-a");
  EXPECT_EQ(refusals.Demote(order, t0 + 1), order) << "a bridge through it clears the refusal";
}
