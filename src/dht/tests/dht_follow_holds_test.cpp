#include "mesh/dht/client/DhtFollowHolds.h"

#include "mesh/dht/client/DhtAskBudget.h"
#include "mesh/dht/client/DhtClient.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <string>

namespace pp::mesh {
namespace {

constexpr int64_t kFirst = DhtClient::kFollowAskPerPeerMs;
constexpr int64_t kTop = DhtClient::kFollowAskHoldTopMs;
constexpr int64_t kStart = 1'000'000;

DhtFollowHolds ClientsHolds() {
  return DhtFollowHolds(kFirst, kTop, DhtClient::kFollowHeldPeers);
}

// A peer asked is held its hold from the ask; each answer that moved nothing doubles the hold, up to the top; a move
// puts it back to the first; no answer leaves it.
TEST(DhtFollowHoldsTest, AnswersThatMoveNothingDoubleTheHoldUpToTheTopAndAMoveEndsIt) {
  DhtFollowHolds holds = ClientsHolds();
  int64_t now = kStart;
  EXPECT_FALSE(holds.Held("x", now));
  holds.Asked("x", now);
  EXPECT_TRUE(holds.Held("x", now + kFirst - 1));
  EXPECT_FALSE(holds.Held("x", now + kFirst));
  int64_t expected = kFirst;
  for (int i = 0; i < 8; ++i) {
    holds.MovedNothing("x");
    expected = std::min(kTop, expected * 2);
    EXPECT_EQ(holds.HoldMs("x"), expected) << i;
    now += expected;
    holds.Asked("x", now);
    EXPECT_TRUE(holds.Held("x", now + expected - 1)) << i;
    EXPECT_FALSE(holds.Held("x", now + expected)) << i;
  }
  EXPECT_EQ(holds.HoldMs("x"), kTop) << "1, 2, 4, 8, 16 minutes, then the top";
  // No answer: nothing is called, and the next ask holds as long.
  now += kTop;
  holds.Asked("x", now);
  EXPECT_EQ(holds.HoldMs("x"), kTop);
  holds.Moved("x");
  EXPECT_EQ(holds.HoldMs("x"), kFirst);
  EXPECT_FALSE(holds.Held("x", now + kFirst));
  EXPECT_FALSE(holds.Held("y", now)) << "one peer's hold holds no other";
}

// The bound at its extreme: asks at the fastest the ceiling lets them go (its 8 at once, each minute), each to another
// peer, each held at the top. The peers kept stop at kFollowHeldPeers; the one forgotten at the next ask was asked a
// full top hold before, so its hold had ended: only how far it had doubled is lost. The others are kept, held.
TEST(DhtFollowHoldsTest, PastTheBoundThePeerAskedLongestAgoIsForgottenItsHoldEnded) {
  DhtFollowHolds holds = ClientsHolds();
  DhtAskBudget ceiling(DhtClient::kUpkeepAsksPerMinute);
  // Built by appending: GCC 12 at -O2 and up warns falsely (-Wrestrict, inside the standard library) on "p" + a
  // temporary std::string.
  const auto peer = [](const size_t i) {
    std::string name = "p";
    name += std::to_string(i);
    return name;
  };
  const auto ask_at = [](const size_t i) {
    return kStart + static_cast<int64_t>(i / DhtClient::kUpkeepAsksPerMinute) * DhtAskBudget::kWindowMs;
  };
  for (size_t i = 0; i < DhtClient::kFollowHeldPeers; ++i) {
    ASSERT_TRUE(ceiling.Take(ask_at(i))) << i;
    holds.Asked(peer(i), ask_at(i));
    for (int d = 0; d < 6; ++d) {
      holds.MovedNothing(peer(i));
    }
    ASSERT_EQ(holds.HoldMs(peer(i)), kTop);
  }
  EXPECT_EQ(holds.Size(), DhtClient::kFollowHeldPeers);
  const size_t next = DhtClient::kFollowHeldPeers;
  const int64_t now = ask_at(next);
  ASSERT_TRUE(ceiling.Take(now)) << "the next ask the ceiling lets go";
  for (size_t i = 0; i < DhtClient::kUpkeepAsksPerMinute; ++i) {
    EXPECT_FALSE(holds.Held(peer(i), now)) << "the first minute's holds have ended " << i;
  }
  holds.Asked(peer(next), now);
  EXPECT_EQ(holds.Size(), DhtClient::kFollowHeldPeers);
  size_t forgotten = 0;
  for (size_t i = 0; i < DhtClient::kFollowHeldPeers; ++i) {
    if (holds.HoldMs(peer(i)) == kFirst) {
      ++forgotten;
      EXPECT_LT(i, DhtClient::kUpkeepAsksPerMinute) << "one asked longest ago";
    } else {
      EXPECT_EQ(holds.HoldMs(peer(i)), kTop) << i;
    }
  }
  EXPECT_EQ(forgotten, 1u);
  EXPECT_TRUE(holds.Held(peer(DhtClient::kUpkeepAsksPerMinute), now)) << "the second minute's still held";
}

} // namespace
} // namespace pp::mesh
