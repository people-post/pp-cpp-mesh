#include "mesh/dht/serve/DhtHelpLimiter.h"
#include "amp/link/AdpMultiaddr.h"

#include <gtest/gtest.h>

#include <memory>
#include <vector>

namespace pp::mesh {
namespace {

using Limit = DhtHelpLimiter::Limit;

struct Clock {
  std::shared_ptr<int64_t> now = std::make_shared<int64_t>(1'000'000);
  DhtClocks Clocks() const {
    return DhtClocks{.steady_ms = [now = now] { return *now; }};
  }
  void Advance(const int64_t ms) const { *now += ms; }
};

DhtHelpLimiter::Ask Known(const std::string& asker) {
  return {asker, "ip4:198.51.100", DhtHelpPriority::Known};
}
DhtHelpLimiter::Ask Stranger(const std::string& asker, const std::string& network) {
  return {asker, network, DhtHelpPriority::Stranger};
}

pp::adp::IpEndpoint V4(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
  pp::adp::IpEndpoint e;
  e.family = pp::adp::IpEndpoint::Family::V4;
  e.addr = {a, b, c, d};
  e.port = 4001;
  return e;
}

pp::amp::LinkSnapshotEx Direct(const std::string& peer, const pp::adp::IpEndpoint& remote) {
  pp::amp::LinkSnapshotEx link;
  link.peer_id = peer;
  link.path_kind = pp::amp::LinkPathKind::Direct;
  link.remote = remote;
  return link;
}

pp::amp::LinkSnapshotEx Carried(const std::string& peer, std::optional<pp::adp::IpEndpoint> under) {
  pp::amp::LinkSnapshotEx link;
  link.peer_id = peer;
  link.path_kind = pp::amp::LinkPathKind::Carrier;
  link.carrier_remote = under;
  return link;
}

TEST(DhtHelpLimiterTest, AnAskerHasOneWalkInFlightAndSixAMinute) {
  Clock clock;
  DhtHelpLimiter limiter({}, clock.Clocks());
  const auto first = limiter.Admit(Known("QmA"));
  ASSERT_TRUE(first.admitted);
  clock.Advance(3000);
  const auto second = limiter.Admit(Known("QmA"));
  EXPECT_FALSE(second.admitted);
  EXPECT_EQ(second.refused_by, Limit::Asker);
  EXPECT_EQ(second.retry_after_ms, kHelpWalkDeadlineMs - 3000) << "its walk ends by its deadline at the latest";
  EXPECT_TRUE(limiter.Admit(Known("QmB")).admitted) << "another asker is not held";

  limiter.Release(first.slot);
  for (int i = 1; i < 6; ++i) {
    const auto next = limiter.Admit(Known("QmA"));
    ASSERT_TRUE(next.admitted) << i;
    limiter.Release(next.slot);
    clock.Advance(1000);
  }
  const auto seventh = limiter.Admit(Known("QmA"));
  EXPECT_FALSE(seventh.admitted);
  EXPECT_EQ(seventh.refused_by, Limit::Asker);
  EXPECT_EQ(seventh.retry_after_ms, 60'000 - 8000) << "until its first walk of the minute leaves the window";
  clock.Advance(seventh.retry_after_ms);
  EXPECT_TRUE(limiter.Admit(Known("QmA")).admitted);
}

TEST(DhtHelpLimiterTest, TheHelperRunsEightAtOnceAndStrangersSixOfThem) {
  Clock clock;
  DhtHelpLimiter limiter({}, clock.Clocks());
  for (int i = 0; i < 6; ++i) {
    ASSERT_TRUE(limiter.Admit(Stranger("QmS" + std::to_string(i), "ip4:203.0.113." + std::to_string(i))).admitted);
  }
  const auto seventh = limiter.Admit(Stranger("QmS6", "ip4:192.0.2"));
  EXPECT_FALSE(seventh.admitted);
  EXPECT_EQ(seventh.refused_by, Limit::Strangers);
  EXPECT_TRUE(limiter.Admit(Known("QmK0")).admitted) << "known askers keep the rest";
  EXPECT_TRUE(limiter.Admit(Known("QmK1")).admitted);
  const auto ninth = limiter.Admit(Known("QmK2"));
  EXPECT_FALSE(ninth.admitted);
  EXPECT_EQ(ninth.refused_by, Limit::Helper);
  EXPECT_EQ(limiter.InFlight(), 8u);
}

TEST(DhtHelpLimiterTest, StrangersFromOneNetworkHaveHalfTheStrangersPool) {
  Clock clock;
  DhtHelpLimiter limiter({}, clock.Clocks());
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(limiter.Admit(Stranger("QmS" + std::to_string(i), "ip4:203.0.113")).admitted);
  }
  const auto fourth = limiter.Admit(Stranger("QmS3", "ip4:203.0.113"));
  EXPECT_FALSE(fourth.admitted);
  EXPECT_EQ(fourth.refused_by, Limit::Network);
  EXPECT_TRUE(limiter.Admit(Stranger("QmS4", "ip4:192.0.2")).admitted) << "another network";
  EXPECT_TRUE(limiter.Admit({"QmK", "ip4:203.0.113", DhtHelpPriority::Known}).admitted)
      << "known askers are not held to it";
}

// The walks a network's strangers begin in a minute count though each has ended: the entry lasts the minute.
TEST(DhtHelpLimiterTest, StrangersFromOneNetworkBeginHalfTheStrangersMinute) {
  Clock clock;
  DhtHelpLimiter limiter({}, clock.Clocks());
  for (int i = 0; i < 45; ++i) {
    const auto walk = limiter.Admit(Stranger("QmS" + std::to_string(i), "ip4:203.0.113"));
    ASSERT_TRUE(walk.admitted) << i;
    limiter.Release(walk.slot);
  }
  clock.Advance(10'000);
  const auto refused = limiter.Admit(Stranger("QmS45", "ip4:203.0.113"));
  EXPECT_FALSE(refused.admitted);
  EXPECT_EQ(refused.refused_by, Limit::Network);
  EXPECT_EQ(refused.retry_after_ms, 50'000) << "until the network's first walk is a minute old";
  EXPECT_TRUE(limiter.Admit(Stranger("QmS46", "ip4:192.0.2")).admitted) << "another network";
  EXPECT_TRUE(limiter.Admit({"QmK", "ip4:203.0.113", DhtHelpPriority::Known}).admitted)
      << "known askers are not held to it";
  clock.Advance(50'000);
  EXPECT_TRUE(limiter.Admit(Stranger("QmS47", "ip4:203.0.113")).admitted);
}

// At the most, a network's minute is the strangers' whole minute: past it, the strangers' pool refuses.
TEST(DhtHelpLimiterTest, AtTheMostOneNetworkBeginsTheStrangersWholeMinute) {
  Clock clock;
  DhtHelpLimits limits;
  limits.network_per_minute = 1000;
  DhtHelpLimiter limiter(limits, clock.Clocks());
  EXPECT_EQ(limiter.Limits().network_per_minute, 90u);
  for (int i = 0; i < 90; ++i) {
    const auto walk = limiter.Admit(Stranger("QmS" + std::to_string(i), "ip4:203.0.113"));
    ASSERT_TRUE(walk.admitted) << i;
    limiter.Release(walk.slot);
  }
  const auto refused = limiter.Admit(Stranger("QmS90", "ip4:192.0.2"));
  EXPECT_FALSE(refused.admitted);
  EXPECT_EQ(refused.refused_by, Limit::Strangers);
}

TEST(DhtHelpLimiterTest, StrangersWithNoNetworkKnownShareOne) {
  Clock clock;
  DhtHelpLimiter limiter({}, clock.Clocks());
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(limiter.Admit(Stranger("QmS" + std::to_string(i), "")).admitted);
  }
  const auto fourth = limiter.Admit(Stranger("QmS3", ""));
  EXPECT_FALSE(fourth.admitted) << "never no limit";
  EXPECT_EQ(fourth.refused_by, Limit::Network);
}

// A peer with a direct link can open carriers on it and nest askers of any PeerId: they and its own direct ask are one
// network, the far side of the link under them (docs/DHT.md § 8.3).
TEST(DhtHelpLimiterTest, AskersAPeerNestsCountAsItsNetwork) {
  Clock clock;
  DhtHelpLimiter limiter({}, clock.Clocks());
  const pp::adp::IpEndpoint at = V4(203, 0, 113, 7);
  std::vector<pp::amp::LinkSnapshotEx> links = {Direct("QmCarrier", at), Carried("QmNested1", at),
                                                Carried("QmNested2", V4(203, 0, 113, 99)), Carried("QmNested3", at)};
  std::vector<DhtHelpLimiter::Admission> admitted;
  for (const auto& link : links) {
    admitted.push_back(limiter.Admit(Stranger(link.peer_id, NetworkOfLink(link))));
  }
  EXPECT_TRUE(admitted[0].admitted);
  EXPECT_TRUE(admitted[1].admitted);
  EXPECT_TRUE(admitted[2].admitted);
  EXPECT_FALSE(admitted[3].admitted);
  EXPECT_EQ(admitted[3].refused_by, Limit::Network) << "a new PeerId is not a new network";
}

TEST(DhtHelpLimiterTest, ARefusalWaitsForEveryLimitThatRefused) {
  Clock clock;
  DhtHelpLimits limits;
  limits.in_flight = 1;
  DhtHelpLimiter limiter(limits, clock.Clocks());
  const auto first = limiter.Admit(Known("QmA"));
  ASSERT_TRUE(first.admitted);
  clock.Advance(7000);
  limiter.Release(first.slot);
  for (int i = 0; i < 5; ++i) {
    const auto next = limiter.Admit(Known("QmA"));
    ASSERT_TRUE(next.admitted);
    limiter.Release(next.slot);
  }
  const auto other = limiter.Admit(Known("QmB"));
  ASSERT_TRUE(other.admitted);
  clock.Advance(1000);
  const auto refused = limiter.Admit(Known("QmA"));
  EXPECT_FALSE(refused.admitted);
  EXPECT_EQ(refused.refused_by, Limit::Asker) << "the asker's own limits are named first";
  EXPECT_EQ(refused.retry_after_ms, 60'000 - 8000) << "the asker's minute, the later of its wait and the helper's";
}

TEST(DhtHelpLimiterTest, EachLimitIsHeldWithinTheOneAboveIt) {
  DhtHelpLimits limits;
  limits.in_flight = 4;
  limits.per_minute = 10;
  limits.strangers_in_flight = 9;
  limits.strangers_per_minute = 50;
  limits.network_in_flight = 7;
  limits.network_per_minute = 30;
  limits.asker_in_flight = 0;
  limits.asker_per_minute = 20;
  DhtHelpLimiter limiter(limits);
  const DhtHelpLimits held = limiter.Limits();
  EXPECT_EQ(held.strangers_in_flight, 4u);
  EXPECT_EQ(held.strangers_per_minute, 10u);
  EXPECT_EQ(held.network_in_flight, 4u);
  EXPECT_EQ(held.network_per_minute, 10u);
  EXPECT_EQ(held.asker_in_flight, 1u);
  EXPECT_EQ(held.asker_per_minute, 10u);
}

// A pool the operator closed is not busy: nothing frees it, so the asker is told the longest wait it takes.
TEST(DhtHelpLimiterTest, AClosedPoolSaysTheLongestWait) {
  Clock clock;
  DhtHelpLimits limits;
  limits.strangers_in_flight = 0;
  DhtHelpLimiter limiter(limits, clock.Clocks());
  const auto refused = limiter.Admit(Stranger("QmS", "ip4:203.0.113"));
  EXPECT_FALSE(refused.admitted);
  EXPECT_EQ(refused.refused_by, Limit::Strangers);
  EXPECT_EQ(refused.retry_after_ms, DhtHelpLimiter::kClosedLimitRetryMs);
  EXPECT_TRUE(limiter.Admit(Known("QmK")).admitted) << "known askers are not held to it";

  limits = {};
  limits.strangers_per_minute = 0;
  limiter.Configure(limits);
  EXPECT_EQ(limiter.Admit(Stranger("QmS2", "ip4:192.0.2")).retry_after_ms, DhtHelpLimiter::kClosedLimitRetryMs);

  limits = {};
  limits.network_per_minute = 0;
  limiter.Configure(limits);
  const auto network_closed = limiter.Admit(Stranger("QmS3", "ip4:192.0.2"));
  EXPECT_FALSE(network_closed.admitted);
  EXPECT_EQ(network_closed.refused_by, Limit::Network);
  EXPECT_EQ(network_closed.retry_after_ms, DhtHelpLimiter::kClosedLimitRetryMs);
  EXPECT_TRUE(limiter.Admit(Known("QmK2")).admitted) << "known askers are not held to it";
}

TEST(DhtHelpLimiterTest, OnlyAdmittedWalksLeaveAnEntryAndIdleOnesGo) {
  Clock clock;
  DhtHelpLimits limits;
  limits.in_flight = 1;
  DhtHelpLimiter limiter(limits, clock.Clocks());
  const auto walk = limiter.Admit(Stranger("QmA", "ip4:203.0.113"));
  ASSERT_TRUE(walk.admitted);
  for (int i = 0; i < 100; ++i) {
    EXPECT_FALSE(limiter.Admit(Stranger("QmR" + std::to_string(i), "ip4:192.0.2")).admitted);
  }
  EXPECT_EQ(limiter.Tracked(), 2u) << "the admitted asker and its network";
  clock.Advance(60'000);
  limiter.Release(walk.slot);
  EXPECT_EQ(limiter.Tracked(), 0u);
  limiter.Release(walk.slot); // twice: nothing
  limiter.Release(12345);     // unknown: nothing
  EXPECT_EQ(limiter.InFlight(), 0u);
}

TEST(DhtHelpLimiterTest, ALinksNetworkIsItsSlash24OrSlash48OrTheLinkUnderIt) {
  EXPECT_EQ(NetworkOfLink(Direct("Qm", V4(203, 0, 113, 7))), "ip4:203.0.113");
  pp::amp::LinkSnapshotEx punched = Direct("Qm", V4(192, 0, 2, 200));
  punched.path_kind = pp::amp::LinkPathKind::Punched;
  EXPECT_EQ(NetworkOfLink(punched), "ip4:192.0.2");

  pp::adp::IpEndpoint v6;
  v6.family = pp::adp::IpEndpoint::Family::V6;
  v6.addr = {0x20, 0x01, 0x0d, 0xb8, 0x00, 0x01, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 1};
  EXPECT_EQ(NetworkOfLink(Direct("Qm", v6)), "ip6:2001:db8:1");
  pp::adp::IpEndpoint mapped;
  mapped.family = pp::adp::IpEndpoint::Family::V6;
  mapped.addr = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 203, 0, 113, 9};
  EXPECT_EQ(NetworkOfLink(Direct("Qm", mapped)), "ip4:203.0.113");

  pp::amp::LinkSnapshotEx carried = Carried("Qm", V4(198, 51, 100, 4));
  carried.remote = V4(203, 0, 113, 7);
  EXPECT_EQ(NetworkOfLink(carried), "ip4:198.51.100") << "the link under it, never a remote of its own";
  EXPECT_EQ(NetworkOfLink(Carried("Qm", std::nullopt)), "") << "the link under it is gone";
  EXPECT_EQ(NetworkOfLink(pp::amp::LinkSnapshotEx{}), "");
}

TEST(DhtHelpLimiterTest, ADialsNetworkIsItsAddressesAndEveryHostnameSharesOne) {
  const std::string peer = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";
  const std::string wire = pp::amp::AdpMultiaddrVersionToken();
  EXPECT_EQ(NetworkOfAddress("/ip4/203.0.113.7/udp/4001/adp/" + wire + "/p2p/" + peer), "ip4:203.0.113");
  EXPECT_EQ(NetworkOfAddress("/ip6/2001:db8:1::5/udp/4001/adp/" + wire + "/p2p/" + peer), "ip6:2001:db8:1");
  EXPECT_EQ(NetworkOfAddress("/dns4/a.example.org/udp/4001/adp/" + wire + "/p2p/" + peer), kHostnameNetwork);
  EXPECT_EQ(NetworkOfAddress("/dns/b.example.net/udp/4001/adp/" + wire + "/p2p/" + peer), kHostnameNetwork);
  EXPECT_EQ(NetworkOfAddress("not an address"), "");
}

} // namespace
} // namespace pp::mesh
