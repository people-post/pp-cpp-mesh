#include "mesh/host/MeshLinkEventLog.h"
#include "mesh/shared/LogKey.h"

#include <gtest/gtest.h>

namespace {

TEST(MeshLinkEventLogTest, FormatsDroppedWithReasonAndAge) {
  pp::amp::LinkEvent event;
  event.kind = pp::amp::LinkEvent::Kind::Dropped;
  event.dial_key = "carrier:QmRelay:3";
  event.peer_id = "QmCaller";
  event.transport = pp::amp::TransportClass::Carrier;
  event.path_kind = pp::amp::LinkPathKind::Carrier;
  event.handle.id.value = 7;
  event.handle.generation = 2;
  event.reason = pp::amp::LinkDropReason::CarrierClosed;
  event.was_connected = true;

  EXPECT_EQ(pp::mesh::FormatLinkEventForLog(event),
            "link dropped key=carrier:QmRelay:3 peer=QmCaller path=carrier dir=in id=7.2 "
            "reason=carrier-closed was_connected=1");
}

TEST(MeshLinkEventLogTest, FormatsKeepaliveCadenceAndDialFailures) {
  pp::amp::LinkEvent dead;
  dead.kind = pp::amp::LinkEvent::Kind::Dropped;
  dead.dial_key = "QmSeed";
  dead.peer_id = "QmSeed";
  dead.reason = pp::amp::LinkDropReason::ConnectionDead;
  dead.was_connected = true;
  dead.keepalive_interval_ms = 10000;
  EXPECT_EQ(pp::mesh::FormatLinkEventForLog(dead),
            "link dropped key=QmSeed peer=QmSeed path=direct dir=in id=0.0 reason=connection-dead was_connected=1 "
            "keepalive_ms=10000");

  pp::amp::LinkEvent failed;
  failed.kind = pp::amp::LinkEvent::Kind::DialFailed;
  failed.dial_key = "QmSeed";
  failed.outbound = true;
  failed.reason = pp::amp::LinkDropReason::HandshakeTimeout;
  EXPECT_EQ(pp::mesh::FormatLinkEventForLog(failed),
            "link dial-failed key=QmSeed peer=- path=direct dir=out id=0.0 reason=handshake-timeout");
}

TEST(MeshLinkEventLogTest, FormatsPathChangeEndpoints) {
  pp::amp::LinkEvent event;
  event.kind = pp::amp::LinkEvent::Kind::PathChanged;
  event.dial_key = "QmPeer";
  event.path_kind = pp::amp::LinkPathKind::Punched;
  event.outbound = true;
  event.previous_remote = pp::adp::IpEndpoint::V4(203, 0, 113, 5, 4001);
  std::array<uint8_t, 16> v6{};
  v6[0] = 0x20;
  v6[1] = 0x01;
  v6[2] = 0x0d;
  v6[3] = 0xb8;
  v6[15] = 0x01;
  event.remote = pp::adp::IpEndpoint::V6(v6, 4002);

  // Neither address published: each by its network part and port (pp-specs cpp-source-layout CS031).
  EXPECT_EQ(pp::mesh::FormatLinkEventForLog(event),
            "link path-changed key=QmPeer peer=- path=punched dir=out id=0.0 from=203.0.113.x:4001 "
            "to=[2001:db8:0:x:x:x:x:x]:4002");
  // A configured seed's address was published: whole. The same host on another port was not.
  const auto published =
      pp::mesh::PublishedAmong({"/ip4/203.0.113.5/udp/4001/adp/2/p2p/QmSeed", "/dns4/seed.test/udp/4001/adp/2"});
  EXPECT_EQ(pp::mesh::FormatLinkEventForLog(event, published),
            "link path-changed key=QmPeer peer=- path=punched dir=out id=0.0 from=203.0.113.5:4001 "
            "to=[2001:db8:0:x:x:x:x:x]:4002");
  EXPECT_FALSE(published(pp::adp::IpEndpoint::V4(203, 0, 113, 5, 4002)));
  // Local addresses are whole either way.
  EXPECT_EQ(pp::mesh::LogLinkEndpoint(pp::adp::IpEndpoint::V4(192, 168, 1, 20, 4001)), "192.168.1.20:4001");
}

// The key and the peer id as a log carries them (CS029): ids at 8 characters past their shared prefix (`Qm`), a
// key's kind and counts whole.
TEST(MeshLinkEventLogTest, ShortensTheKeyAndPeerIds) {
  pp::amp::LinkEvent event;
  event.kind = pp::amp::LinkEvent::Kind::Connected;
  event.dial_key = "carrier:QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP:3";
  event.peer_id = "QmeKYz9h9AozszFqAkRzwxx4xGheEMYRVrLHuh7EMG7Bie";
  event.path_kind = pp::amp::LinkPathKind::Carrier;
  EXPECT_EQ(pp::mesh::FormatLinkEventForLog(event),
            "link connected key=carrier:QmTWkSQAcG:3 peer=QmeKYz9h9A path=carrier dir=in id=0.0");
}

TEST(MeshLogKeyTest, KindsAndCountsStayIdsShorten) {
  EXPECT_EQ(pp::mesh::LogKey("QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP"), "QmTWkSQAcG");
  EXPECT_EQ(pp::mesh::LogKey("dialback:probe:QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP"),
            "dialback:probe:QmTWkSQAcG");
  EXPECT_EQ(pp::mesh::LogKey("amp:burst:2:QmTWkSQA"), "amp:burst:2:QmTWkSQA");
  EXPECT_EQ(pp::mesh::LogKey("call:9f3b2c71e0d4a8b6"), "call:9f3b2c71");
  EXPECT_EQ(pp::mesh::LogKey("server"), "server");
  EXPECT_EQ(pp::mesh::LogKey("/ip4/203.0.113.7/udp/4001/adp/2"),
            pp::logging::LogAddress("/ip4/203.0.113.7/udp/4001/adp/2"));
}

} // namespace
