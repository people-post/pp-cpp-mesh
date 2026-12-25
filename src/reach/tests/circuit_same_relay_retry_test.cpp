// One retry at a relay per circuit reach (H013's or the sticky one's), which of them is announced, and where in the
// walk's order each runs.
#include "mesh/reach/CircuitSameRelayRetry.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

using Err = CircuitTunnelErr;

const std::string kRelay = "12D3KooWRelay";

struct Tally {
  int retries = 0;
  int announced = 0;
  int later = 0;
};

/** Misses `codes` at one relay in turn, as a walk does: the retries it was given, and how many were announced. */
Tally MissAtOneRelay(const std::vector<Err>& codes, const bool advertised, const bool sticky) {
  const std::vector<std::string> advertised_relays =
      advertised ? std::vector<std::string>{kRelay} : std::vector<std::string>{};
  std::vector<std::string> retried;
  Tally tally;
  std::size_t started = 0;
  for (const Err code : codes) {
    ++started;
    const CircuitSameRelayRetry again =
        TakeSameRelayRetry(code, kRelay, advertised_relays, sticky ? kRelay : std::string(), started, retried);
    tally.retries += again.retry ? 1 : 0;
    tally.announced += again.announce ? 1 : 0;
    tally.later += again.later ? 1 : 0;
  }
  return tally;
}

// A `not registered` answered just before the dialer's deadline reads as a timeout on a slow path: at a relay the
// target advertised it takes the same one retry, but unannounced, since the relay may only hang.
TEST(CircuitSameRelayRetryTest, ATimeoutAtAnAdvertisedRelayRetriesOnceUnannounced) {
  const Tally tally = MissAtOneRelay({Err::Timeout, Err::Timeout, Err::Timeout}, /*advertised=*/true, false);
  EXPECT_EQ(tally.retries, 1);
  EXPECT_EQ(tally.announced, 0) << "a relay that only hangs is not told as chosen";
  EXPECT_EQ(tally.later, 1) << "it waits behind the relays not yet tried";
}

TEST(CircuitSameRelayRetryTest, NotRegisteredAtAnAdvertisedRelayRetriesOnceAnnounced) {
  const Tally tally = MissAtOneRelay({Err::TargetNotReserved, Err::TargetNotReserved}, /*advertised=*/true, false);
  EXPECT_EQ(tally.retries, 1);
  EXPECT_EQ(tally.announced, 1) << "the target re-parks there while the retry runs";
  EXPECT_EQ(tally.later, 0) << "it goes before the relays not yet tried";
}

TEST(CircuitSameRelayRetryTest, ATimeoutAtARelayNotAdvertisedIsNotRetried) {
  EXPECT_EQ(MissAtOneRelay({Err::Timeout, Err::Timeout}, false, false).retries, 0);
  EXPECT_EQ(MissAtOneRelay({Err::TargetNotReserved}, false, false).retries, 0);
}

// The relay the target advertised is also the sticky one: one retry, not one from each rule, whichever comes first.
TEST(CircuitSameRelayRetryTest, AStickyAdvertisedRelayGetsOneRetryNotTwo) {
  const std::vector<std::vector<Err>> orders = {
      {Err::TargetNotReserved, Err::TargetNotReserved, Err::TargetNotReserved},
      {Err::Timeout, Err::Timeout, Err::Timeout},
      {Err::TargetNotReserved, Err::TargetUnreachable, Err::Timeout},
      {Err::TargetUnreachable, Err::TargetNotReserved, Err::Timeout},
  };
  for (const auto& order : orders) {
    EXPECT_EQ(MissAtOneRelay(order, /*advertised=*/true, /*sticky=*/true).retries, 1)
        << "first miss " << static_cast<int>(order.front());
  }
}

TEST(CircuitSameRelayRetryTest, TheStickyRelayAloneRetriesOnceUnannounced) {
  const Tally tally = MissAtOneRelay({Err::TargetUnreachable, Err::Timeout}, false, /*sticky=*/true);
  EXPECT_EQ(tally.retries, 1);
  EXPECT_EQ(tally.announced, 0);
  EXPECT_EQ(MissAtOneRelay({Err::Timeout}, false, true).later, 0) << "the sticky one goes first, after a timeout too";
  EXPECT_EQ(MissAtOneRelay({Err::RelayBusy}, false, true).retries, 0) << "not a fast fail";
}

/**
 * Walks `relays` one bridge at a time, every bridge missing with its relay's code in `misses`, up to `cap` bridges:
 * the relays bridged, in order.
 */
std::vector<std::string> WalkOrder(const std::vector<std::string>& relays, const std::vector<std::string>& advertised,
                                   const std::map<std::string, Err>& misses, const std::size_t cap) {
  std::vector<std::string> again;
  std::vector<std::string> later;
  std::vector<std::string> retried;
  std::size_t next = 0;
  std::vector<std::string> order;
  while (order.size() < cap) {
    const std::optional<CircuitNextRelay> pick = TakeNextCircuitRelay(again, relays, next, later);
    if (!pick) {
      break;
    }
    order.push_back(pick->relay);
    const CircuitSameRelayRetry retry =
        TakeSameRelayRetry(misses.at(pick->relay), pick->relay, advertised, std::string(), order.size(), retried);
    if (retry.retry) {
      (retry.later ? later : again).push_back(pick->relay);
    }
  }
  return order;
}

using Order = std::vector<std::string>;

// A retry after a timeout never takes a bridge from a relay not yet tried.
TEST(CircuitSameRelayRetryTest, TimeoutRetriesWaitForTheRelaysNotYetTried) {
  const std::map<std::string, Err> misses = {{"A", Err::Timeout}, {"B", Err::Timeout}, {"C", Err::RelayBusy}};
  EXPECT_EQ(WalkOrder({"A", "B", "C"}, {"A", "B"}, misses, 10), (Order{"A", "B", "C", "A", "B"}));
  EXPECT_EQ(WalkOrder({"A", "B", "C"}, {"A", "B"}, misses, 4), (Order{"A", "B", "C", "A"}))
      << "with the walk's 4 bridges, the untried relay still has its one";
}

TEST(CircuitSameRelayRetryTest, TimeoutRetriesRunWhenNoRelayIsLeftUntried) {
  const std::map<std::string, Err> misses = {{"A", Err::Timeout}, {"B", Err::Timeout}};
  EXPECT_EQ(WalkOrder({"A", "B"}, {"A", "B"}, misses, 10), (Order{"A", "B", "A", "B"}));
}

TEST(CircuitSameRelayRetryTest, NotRegisteredRetriesGoBeforeTheRelaysNotYetTried) {
  const std::map<std::string, Err> misses = {{"A", Err::TargetNotReserved}, {"C", Err::RelayBusy}};
  EXPECT_EQ(WalkOrder({"A", "C"}, {"A"}, misses, 10), (Order{"A", "A", "C"}));
}

} // namespace
} // namespace pp::mesh
