#include "mesh/dht/client/DhtHelpers.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <vector>

// What a helped lookup keeps about its helpers (docs/DHT.md § 8.4): the order, a target's shift, the holds.
namespace pp::mesh {
namespace {

struct Clock {
  std::shared_ptr<int64_t> now = std::make_shared<int64_t>(1'000'000);
  DhtClocks Clocks() const {
    return DhtClocks{.steady_ms = [now = now] { return *now; }};
  }
  void Advance(const int64_t ms) const { *now += ms; }
};

const std::vector<std::string> kHelpers = {"h1", "h2", "h3", "h4", "h5"};

std::vector<uint8_t> Secret(const size_t n, const uint8_t fill = 7) {
  return std::vector<uint8_t>(n, fill);
}

std::string Target(const int i) {
  return "target-" + std::to_string(i);
}

TEST(DhtHelpersTest, InTurnStartsEachLookupAtTheNextHelper) {
  DhtHelpers helpers;
  EXPECT_EQ(helpers.Configure(DhtHelperOrder::InTurn, {}), DhtHelperOrder::InTurn);
  for (size_t i = 0; i < 2 * kHelpers.size(); ++i) {
    const std::vector<std::string> order = helpers.OrderFor(Target(1), kHelpers);
    ASSERT_EQ(order.size(), kHelpers.size());
    EXPECT_EQ(order.front(), kHelpers[i % kHelpers.size()]);
    EXPECT_EQ(std::set<std::string>(order.begin(), order.end()).size(), kHelpers.size());
  }
}

TEST(DhtHelpersTest, AHelperListedTwiceOrEmptyIsAskedOnceOrNot) {
  DhtHelpers helpers;
  EXPECT_EQ(helpers.OrderFor(Target(1), {"h1", "", "h1", "h2"}), (std::vector<std::string>{"h1", "h2"}));
  EXPECT_TRUE(helpers.OrderFor(Target(1), {}).empty());
  EXPECT_TRUE(helpers.OrderFor(Target(1), {""}).empty());
}

TEST(DhtHelpersTest, ByTargetGivesEachTargetItsOwnOrderUnderTheSecret) {
  DhtHelpers helpers;
  ASSERT_EQ(helpers.Configure(DhtHelperOrder::ByTarget, Secret(32)), DhtHelperOrder::ByTarget);
  std::set<std::string> firsts;
  for (int t = 0; t < 64; ++t) {
    const std::vector<std::string> order = helpers.OrderFor(Target(t), kHelpers);
    EXPECT_EQ(order, helpers.OrderFor(Target(t), kHelpers)) << "the same target, the same order";
    firsts.insert(order.front());
  }
  EXPECT_EQ(firsts.size(), kHelpers.size()) << "targets spread over the helpers";

  // The same secret gives the same orders (a consumer keeps it across restarts); another gives others.
  DhtHelpers same;
  ASSERT_EQ(same.Configure(DhtHelperOrder::ByTarget, Secret(32)), DhtHelperOrder::ByTarget);
  DhtHelpers other;
  ASSERT_EQ(other.Configure(DhtHelperOrder::ByTarget, Secret(32, 9)), DhtHelperOrder::ByTarget);
  size_t differs = 0;
  for (int t = 0; t < 64; ++t) {
    EXPECT_EQ(same.OrderFor(Target(t), kHelpers), helpers.OrderFor(Target(t), kHelpers));
    differs += other.OrderFor(Target(t), kHelpers) != helpers.OrderFor(Target(t), kHelpers) ? 1 : 0;
  }
  EXPECT_GT(differs, 32u);
}

TEST(DhtHelpersTest, ByTargetOrderDoesNotDependOnTheListsOrder) {
  DhtHelpers helpers;
  ASSERT_EQ(helpers.Configure(DhtHelperOrder::ByTarget, Secret(16)), DhtHelperOrder::ByTarget);
  std::vector<std::string> reversed(kHelpers.rbegin(), kHelpers.rend());
  for (int t = 0; t < 16; ++t) {
    EXPECT_EQ(helpers.OrderFor(Target(t), kHelpers), helpers.OrderFor(Target(t), reversed));
  }
}

TEST(DhtHelpersTest, ASecretShorterThanTheLeastLeavesTheOrderInTurn) {
  DhtHelpers helpers;
  EXPECT_EQ(helpers.Configure(DhtHelperOrder::ByTarget, Secret(kHelperOrderSecretLeastBytes - 1)),
            DhtHelperOrder::InTurn);
  EXPECT_EQ(helpers.Order(), DhtHelperOrder::InTurn);
  EXPECT_EQ(helpers.OrderFor(Target(1), kHelpers).front(), "h1");
  EXPECT_EQ(helpers.OrderFor(Target(1), kHelpers).front(), "h2") << "in turn, not by target";
  EXPECT_EQ(helpers.Configure(DhtHelperOrder::ByTarget, Secret(1)), DhtHelperOrder::InTurn);
  EXPECT_EQ(helpers.Configure(DhtHelperOrder::ByTarget, Secret(kHelperOrderSecretLeastBytes)),
            DhtHelperOrder::ByTarget);
}

TEST(DhtHelpersTest, AVeryLongSecretIsTaken) {
  DhtHelpers helpers;
  ASSERT_EQ(helpers.Configure(DhtHelperOrder::ByTarget, Secret(1 << 20)), DhtHelperOrder::ByTarget);
  const std::vector<std::string> order = helpers.OrderFor(Target(3), kHelpers);
  EXPECT_EQ(order.size(), kHelpers.size());
  EXPECT_EQ(order, helpers.OrderFor(Target(3), kHelpers));
}

TEST(DhtHelpersTest, NoSecretDrawsOneThatLastsAcrossConfigures) {
  DhtHelpers helpers;
  ASSERT_EQ(helpers.Configure(DhtHelperOrder::ByTarget, {}), DhtHelperOrder::ByTarget);
  std::vector<std::vector<std::string>> before;
  for (int t = 0; t < 16; ++t) {
    before.push_back(helpers.OrderFor(Target(t), kHelpers));
  }
  // Configured again (a host re-configures as its query peers change): the drawn secret stays.
  ASSERT_EQ(helpers.Configure(DhtHelperOrder::ByTarget, {}), DhtHelperOrder::ByTarget);
  for (int t = 0; t < 16; ++t) {
    EXPECT_EQ(helpers.OrderFor(Target(t), kHelpers), before[static_cast<size_t>(t)]);
  }
  // Another object (another start) draws its own.
  DhtHelpers restarted;
  ASSERT_EQ(restarted.Configure(DhtHelperOrder::ByTarget, {}), DhtHelperOrder::ByTarget);
  size_t differs = 0;
  for (int t = 0; t < 16; ++t) {
    differs += restarted.OrderFor(Target(t), kHelpers) != before[static_cast<size_t>(t)] ? 1 : 0;
  }
  EXPECT_GT(differs, 0u);
}

TEST(DhtHelpersTest, ANotFoundMovesThatTargetsNextLookupOneFurtherForThirtyMinutes) {
  Clock clock;
  DhtHelpers helpers(clock.Clocks());
  ASSERT_EQ(helpers.Configure(DhtHelperOrder::ByTarget, Secret(32)), DhtHelperOrder::ByTarget);
  const std::vector<std::string> first = helpers.OrderFor(Target(1), kHelpers);
  const std::vector<std::string> other = helpers.OrderFor(Target(2), kHelpers);
  helpers.NoteNotFound(Target(1));
  EXPECT_EQ(helpers.ShiftOf(Target(1)), 1u);
  std::vector<std::string> moved = helpers.OrderFor(Target(1), kHelpers);
  EXPECT_EQ(moved.front(), first[1]);
  EXPECT_EQ(moved.back(), first.front());
  EXPECT_EQ(helpers.OrderFor(Target(2), kHelpers), other) << "another target keeps its order";

  helpers.NoteNotFound(Target(1));
  EXPECT_EQ(helpers.OrderFor(Target(1), kHelpers).front(), first[2]);
  // Moved on past its first three: back to its first, not on to the rest of the list.
  helpers.NoteNotFound(Target(1));
  EXPECT_EQ(helpers.OrderFor(Target(1), kHelpers), first);

  helpers.NoteNotFound(Target(1));
  clock.Advance(kHelperShiftMs - 1);
  EXPECT_EQ(helpers.OrderFor(Target(1), kHelpers).front(), first[1]);
  clock.Advance(1);
  EXPECT_EQ(helpers.ShiftOf(Target(1)), 0u);
  EXPECT_EQ(helpers.OrderFor(Target(1), kHelpers), first) << "the shift ends after 30 min";
}

// Most helped lookups are of a peer that is simply not there: each ends in an honest NotFound, so the shift must not
// carry the target round the whole list (docs/DHT.md § 8.4).
TEST(DhtHelpersTest, TenMissesInARowShowATargetToItsFirstThreeHelpersOnly) {
  Clock clock;
  DhtHelpers helpers(clock.Clocks());
  ASSERT_EQ(helpers.Configure(DhtHelperOrder::ByTarget, Secret(32)), DhtHelperOrder::ByTarget);
  const std::vector<std::string> first = helpers.OrderFor(Target(1), kHelpers);
  std::set<std::string> asked_first;
  for (int miss = 0; miss < 10; ++miss) {
    asked_first.insert(helpers.OrderFor(Target(1), kHelpers).front());
    helpers.NoteNotFound(Target(1));
    clock.Advance(60 * 1000); // the negative cache's 60 s: each miss is a new lookup
  }
  EXPECT_EQ(asked_first, (std::set<std::string>(first.begin(), first.begin() + kHelpersAskedPerLookup)));
  // With fewer helpers than that, the shift goes round those listed.
  const std::vector<std::string> two = {"h1", "h2"};
  const std::vector<std::string> two_first = helpers.OrderFor(Target(2), two);
  helpers.NoteNotFound(Target(2));
  EXPECT_EQ(helpers.OrderFor(Target(2), two).front(), two_first[1]);
  helpers.NoteNotFound(Target(2));
  EXPECT_EQ(helpers.OrderFor(Target(2), two), two_first);
}

TEST(DhtHelpersTest, InTurnKeepsNoShift) {
  DhtHelpers helpers;
  helpers.NoteNotFound(Target(1));
  EXPECT_EQ(helpers.ShiftOf(Target(1)), 0u);
}

TEST(DhtHelpersTest, ShiftsAreKeptForAtMostTheirBoundOfTargetsTheOldestGoingFirst) {
  Clock clock;
  DhtHelpers helpers(clock.Clocks());
  ASSERT_EQ(helpers.Configure(DhtHelperOrder::ByTarget, Secret(32)), DhtHelperOrder::ByTarget);
  for (int t = 0; t < static_cast<int>(kHelperShiftTargets); ++t) {
    helpers.NoteNotFound(Target(t));
    clock.Advance(1);
  }
  EXPECT_EQ(helpers.ShiftOf(Target(0)), 1u);
  helpers.NoteNotFound(Target(-1)); // one more: the oldest goes
  EXPECT_EQ(helpers.ShiftOf(Target(0)), 0u);
  EXPECT_EQ(helpers.ShiftOf(Target(1)), 1u);
  EXPECT_EQ(helpers.ShiftOf(Target(-1)), 1u);
  // A target already kept moves on without dropping anyone.
  helpers.NoteNotFound(Target(1));
  EXPECT_EQ(helpers.ShiftOf(Target(1)), 2u);
  EXPECT_EQ(helpers.ShiftOf(Target(2)), 1u);
}

TEST(DhtHelpersTest, RetryAfterIsTakenWithinItsBounds) {
  EXPECT_EQ(DhtHelpers::RetryAfterMs(std::nullopt), kRetryAfterAbsentMs);
  EXPECT_EQ(DhtHelpers::RetryAfterMs(0), kRetryAfterLeastMs);
  EXPECT_EQ(DhtHelpers::RetryAfterMs(-1), kRetryAfterLeastMs);
  EXPECT_EQ(DhtHelpers::RetryAfterMs(std::numeric_limits<int64_t>::min()), kRetryAfterLeastMs);
  EXPECT_EQ(DhtHelpers::RetryAfterMs(kRetryAfterLeastMs - 1), kRetryAfterLeastMs);
  EXPECT_EQ(DhtHelpers::RetryAfterMs(kRetryAfterLeastMs), kRetryAfterLeastMs);
  EXPECT_EQ(DhtHelpers::RetryAfterMs(4321), 4321);
  EXPECT_EQ(DhtHelpers::RetryAfterMs(kRetryAfterMostMs), kRetryAfterMostMs);
  EXPECT_EQ(DhtHelpers::RetryAfterMs(kRetryAfterMostMs + 1), kRetryAfterMostMs);
  EXPECT_EQ(DhtHelpers::RetryAfterMs(std::numeric_limits<int64_t>::max()), kRetryAfterMostMs);
}

TEST(DhtHelpersTest, AHeldHelperIsHeldForItsRetryAfter) {
  Clock clock;
  DhtHelpers helpers(clock.Clocks());
  helpers.Hold("h1", 0);                                   // taken as the least
  helpers.Hold("h2", std::numeric_limits<int64_t>::max()); // taken as the most
  helpers.Hold("h3", std::nullopt);                        // absent
  EXPECT_EQ(helpers.HeldCount(), 3u);
  clock.Advance(kRetryAfterLeastMs - 1);
  EXPECT_TRUE(helpers.Held("h1"));
  clock.Advance(1);
  EXPECT_FALSE(helpers.Held("h1"));
  clock.Advance(kRetryAfterAbsentMs - kRetryAfterLeastMs - 1);
  EXPECT_TRUE(helpers.Held("h3"));
  clock.Advance(1);
  EXPECT_FALSE(helpers.Held("h3"));
  clock.Advance(kRetryAfterMostMs - kRetryAfterAbsentMs - 1);
  EXPECT_TRUE(helpers.Held("h2"));
  clock.Advance(1);
  EXPECT_FALSE(helpers.Held("h2"));
  EXPECT_EQ(helpers.HeldCount(), 0u);
}

// Built by appending: GCC 12 at -O2 and up warns falsely (-Wrestrict, inside the standard library) on "h" + a
// temporary std::string.
std::string HelperNamed(const size_t i) {
  std::string name = "h";
  name += std::to_string(i);
  return name;
}

std::vector<std::string> Listed(const size_t n) {
  std::vector<std::string> out;
  for (size_t i = 0; i < n; ++i) {
    out.push_back(HelperNamed(i));
  }
  return out;
}

TEST(DhtHelpersTest, ALookupAsksAtMostThreeHelpers) {
  const std::vector<std::string> order = Listed(5);
  EXPECT_EQ(DhtHelpers::NextToAsk(order, 0, 0, {}), 0u);
  EXPECT_EQ(DhtHelpers::NextToAsk(order, 2, kHelpersAskedPerLookup - 1, {}), 2u);
  EXPECT_EQ(DhtHelpers::NextToAsk(order, 3, kHelpersAskedPerLookup, {}), std::nullopt);
  EXPECT_EQ(DhtHelpers::NextToAsk({}, 0, 0, {}), std::nullopt) << "an empty list: nobody";
  EXPECT_EQ(DhtHelpers::NextToAsk(order, order.size(), 0, {}), std::nullopt) << "past the end";
}

TEST(DhtHelpersTest, SkippedHelpersAreNotCountedAsAskedButTheirPlacesAre) {
  const std::vector<std::string> order = Listed(kHelpersLookedAtPerLookup + 2);
  // Every one held but the last within the bound: that one is asked, with none asked before it.
  const auto held_before = [](const size_t first_free) {
    return [first_free](const std::string& helper) { return std::stoul(helper.substr(1)) < first_free; };
  };
  EXPECT_EQ(DhtHelpers::NextToAsk(order, 0, 0, held_before(kHelpersLookedAtPerLookup - 1)),
            kHelpersLookedAtPerLookup - 1);
  // The first free one is past the bound: nobody, however long the list.
  EXPECT_EQ(DhtHelpers::NextToAsk(order, 0, 0, held_before(kHelpersLookedAtPerLookup)), std::nullopt);
  EXPECT_EQ(DhtHelpers::NextToAsk(order, 0, 0, held_before(order.size())), std::nullopt);
  EXPECT_EQ(DhtHelpers::NextToAsk(order, 0, 0, held_before(0)), 0u);
}

// The exact case at the unit level, not in the helped-lookup harness: an ask again refused here needs this host's link
// caps full at that one moment, and a fourth helper reached needs more hosts than the harness's three.
TEST(DhtHelpersTest, ARoundCountsAHelperOnceFromTheFirstAskThatReachedIt) {
  DhtHelpedRound round(Listed(6));
  const auto none = [](const std::string&) { return false; };
  // h0 answers `unfinished`, and its ask again is refused here: h0 still counts once, and only once.
  ASSERT_EQ(round.Next(none), "h0");
  round.Reached();
  EXPECT_TRUE(round.AskAgain());
  EXPECT_FALSE(round.AskAgain()) << "asked again once only";
  // (the ask again refused here: no Reached)
  round.PassOn();
  EXPECT_EQ(round.Asked(), 1u);
  // h1 is the same, twice over in effect: answered, asked again, reached again.
  ASSERT_EQ(round.Next(none), "h1");
  round.Reached();
  EXPECT_TRUE(round.AskAgain());
  round.Reached();
  round.PassOn();
  EXPECT_EQ(round.Asked(), 2u);
  // h2's first ask is refused here: it does not count, and the lookup goes on to h3.
  ASSERT_EQ(round.Next(none), "h2");
  round.PassOn();
  EXPECT_EQ(round.Asked(), 2u);
  ASSERT_EQ(round.Next(none), "h3");
  round.Reached();
  round.PassOn();
  EXPECT_EQ(round.Asked(), kHelpersAskedPerLookup);
  EXPECT_EQ(round.Next(none), std::nullopt) << "three asked: no more";
}

TEST(DhtHelpersTest, ARoundSkipsHeldHelpersWithinItsBound) {
  DhtHelpedRound round(Listed(kHelpersLookedAtPerLookup + 1));
  const auto held_but_last = [](const std::string& helper) { return helper != HelperNamed(kHelpersLookedAtPerLookup); };
  EXPECT_EQ(round.Next(held_but_last), std::nullopt) << "the one free helper is past the places looked at";
  DhtHelpedRound empty({});
  EXPECT_TRUE(empty.Empty());
  EXPECT_EQ(empty.Next({}), std::nullopt);
}

} // namespace
} // namespace pp::mesh
