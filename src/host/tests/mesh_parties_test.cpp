#include "mesh/host/MeshParties.h"

#include "mesh/dht/DhtTypes.h"
#include "mesh/l4/shared/L4ProtocolIds.h"

#include <gtest/gtest.h>

#include <string>

// Who a host talks to (v14.6.0; pp-specs node-services NS018): the parties log, fed by Amp's link events and channel
// opens, counted by the hour over 24 hours.

namespace pp::mesh {
namespace {

constexpr int64_t kHour = 60 * 60 * 1000;
constexpr int64_t kT0 = 1'766'000'000'000; // a fixed Unix ms

pp::amp::LinkEvent Connected(const std::string& peer, const bool outbound) {
  pp::amp::LinkEvent event;
  event.kind = pp::amp::LinkEvent::Kind::Connected;
  event.peer_id = peer;
  event.outbound = outbound;
  event.remote = pp::adp::IpEndpoint::V4(52, 1, 2, 3, 4001);
  return event;
}

pp::amp::ChannelOpenEvent Channel(const std::string& peer, const std::string& protocol, const bool outbound) {
  pp::amp::ChannelOpenEvent event;
  event.peer_id = peer;
  event.protocol_id = protocol;
  event.outbound = outbound;
  return event;
}

TEST(MeshPartiesTest, EachPeerSaysWhoOpenedWhyAndHowOften) {
  MeshPartiesLog log;
  log.OnLink(Connected("seed", /*outbound=*/true), kT0);
  log.OnChannel(Channel("seed", kDhtProtocolId, true), kT0 + 1);
  log.OnChannel(Channel("seed", kDhtProtocolId, true), kT0 + 2);
  log.OnChannel(Channel("seed", kCircuitProtocolId, true), kT0 + 3);
  log.OnLink(Connected("friend", /*outbound=*/false), kT0 + 4);
  log.OnChannel(Channel("friend", "/product/chat/1", false), kT0 + 5);
  log.OnLink(pp::amp::LinkEvent{}, kT0 + 6); // a link that never finished MSH: no PeerId, not a party

  const auto parties = log.Snapshot({"seed"}, kT0 + 10, 10);
  ASSERT_EQ(parties.size(), 2u);
  const MeshParty& seed = parties[0];
  EXPECT_EQ(seed.peer_id, "seed") << "most frequent first";
  EXPECT_EQ(seed.count, 4u);
  EXPECT_EQ(seed.links_opened_by_us, 1u);
  EXPECT_EQ(seed.links_opened_by_them, 0u);
  EXPECT_EQ(seed.asked, (std::map<std::string, uint32_t>{{"lookup", 2}, {"relay", 1}}));
  EXPECT_TRUE(seed.opened.empty());
  EXPECT_TRUE(seed.configured_seed);
  EXPECT_EQ(seed.address, "52.1.2.3:4001");
  EXPECT_EQ(seed.last_at_ms, kT0 + 3);
  const MeshParty& peer = parties[1];
  EXPECT_EQ(peer.links_opened_by_them, 1u);
  EXPECT_EQ(peer.opened, (std::map<std::string, uint32_t>{{"/product/chat/1", 1}})) << "what the peer opened, by id";
  EXPECT_FALSE(peer.configured_seed);

  EXPECT_EQ(log.Snapshot({}, kT0 + 10, 1).size(), 1u) << "at most max";
}

TEST(MeshPartiesTest, TheWindowIsTwentyFourHours) {
  MeshPartiesLog log;
  log.OnChannel(Channel("p", kDhtProtocolId, true), kT0);
  log.OnChannel(Channel("p", kDhtProtocolId, true), kT0 + 20 * kHour);
  auto parties = log.Snapshot({}, kT0 + 23 * kHour, 10);
  ASSERT_EQ(parties.size(), 1u);
  EXPECT_EQ(parties[0].count, 2u);
  parties = log.Snapshot({}, kT0 + 25 * kHour, 10);
  ASSERT_EQ(parties.size(), 1u);
  EXPECT_EQ(parties[0].count, 1u) << "the first is out of the window";
  EXPECT_TRUE(log.Snapshot({}, kT0 + 45 * kHour, 10).empty());
}

TEST(MeshPartiesTest, ItKeepsAtMostTheCapTheLeastRecentOut) {
  MeshPartiesLog log;
  for (size_t i = 0; i <= MeshPartiesLog::kMaxPeers; ++i) {
// GCC 12 at -O2 and up warns falsely on a string literal + std::string here (inside the standard library's memcpy;
// GCC 13 does not): the code is right as written.
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ == 12
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wrestrict"
#endif
    log.OnChannel(Channel("p" + std::to_string(i), kDhtProtocolId, true), kT0 + static_cast<int64_t>(i));
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ == 12
#pragma GCC diagnostic pop
#endif
  }
  const auto parties = log.Snapshot({}, kT0 + 10'000, MeshPartiesLog::kMaxPeers + 10);
  EXPECT_EQ(parties.size(), MeshPartiesLog::kMaxPeers);
  for (const MeshParty& party : parties) {
    EXPECT_NE(party.peer_id, "p0") << "the least recent went";
  }
}

TEST(MeshPartiesTest, PurposesNameTheMeshsProtocols) {
  EXPECT_EQ(MeshPartyPurpose(kDhtProtocolId), "lookup");
  EXPECT_EQ(MeshPartyPurpose("/pp-mesh/directory/1.0.0"), "directory");
  EXPECT_EQ(MeshPartyPurpose("/pp-mesh/reach/1.0.0"), "reach_probe");
  EXPECT_EQ(MeshPartyPurpose(kCircuitProtocolId), "relay");
  EXPECT_EQ(MeshPartyPurpose("/product/files/2"), "/product/files/2");
}

} // namespace
} // namespace pp::mesh
