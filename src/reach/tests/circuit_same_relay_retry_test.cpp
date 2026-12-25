// One retry at a relay per circuit reach (H013's or the sticky one's), and which of them is announced.
#include "mesh/reach/CircuitSameRelayRetry.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace pp::mesh {
namespace {

using Err = CircuitTunnelErr;

const std::string kRelay = "12D3KooWRelay";

struct Tally {
  int retries = 0;
  int announced = 0;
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
  }
  return tally;
}

// A `not registered` answered just before the dialer's deadline reads as a timeout on a slow path: at a relay the
// target advertised it takes the same one retry, but unannounced, since the relay may only hang.
TEST(CircuitSameRelayRetryTest, ATimeoutAtAnAdvertisedRelayRetriesOnceUnannounced) {
  const Tally tally = MissAtOneRelay({Err::Timeout, Err::Timeout, Err::Timeout}, /*advertised=*/true, false);
  EXPECT_EQ(tally.retries, 1);
  EXPECT_EQ(tally.announced, 0) << "a relay that only hangs is not told as chosen";
}

TEST(CircuitSameRelayRetryTest, NotRegisteredAtAnAdvertisedRelayRetriesOnceAnnounced) {
  const Tally tally = MissAtOneRelay({Err::TargetNotReserved, Err::TargetNotReserved}, /*advertised=*/true, false);
  EXPECT_EQ(tally.retries, 1);
  EXPECT_EQ(tally.announced, 1) << "the target re-parks there while the retry runs";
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
  EXPECT_EQ(MissAtOneRelay({Err::RelayBusy}, false, true).retries, 0) << "not a fast fail";
}

} // namespace
} // namespace pp::mesh
