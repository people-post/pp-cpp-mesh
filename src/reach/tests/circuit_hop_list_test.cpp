#include "mesh/reach/relays/CircuitHopList.h"

#include "mesh/reach/relays/CircuitHopParts.h"
#include "mesh/types/RelayScope.h"

#include <gtest/gtest.h>

namespace pp::mesh {
namespace {

ContactHopRow ContactRow(const std::string& peer_id, const std::string& ma = {}) {
  ContactHopRow row{peer_id, {}};
  if (!ma.empty()) {
    row.second.push_back(ma);
  }
  return row;
}

TEST(MeshHopPolicyTest, CircuitOrdersContactsBeforeSeeds) {
  auto contacts = CollectContactHopCandidates({ContactRow("12D3KooWFriend")});
  auto seeds =
      CollectSeedHopCandidates({"/ip4/1.2.3.4/tcp/443/p2p/12D3KooWCmqCKgBL47m25WzUgiAPayf3GqKiRosmPvAqp2MQUFYR"});
  auto ordered = OrderCircuitHops(contacts, {}, {}, seeds, true);
  ASSERT_EQ(ordered.size(), 2u);
  EXPECT_EQ(ordered[0].peer_id, "12D3KooWFriend");
  EXPECT_EQ(ordered[0].affinity, MeshHopAffinity::Contact);
  EXPECT_EQ(ordered[1].affinity, MeshHopAffinity::OrgSeed);
}

TEST(MeshHopPolicyTest, CircuitOrdersContactsDirectoryThenSeeds) {
  auto contacts = CollectContactHopCandidates({ContactRow("12D3KooWFriend")});
  MeshDirectoryNode dir;
  dir.peer_id = "12D3KooWNode";
  dir.multiaddrs = {"/ip4/9.9.9.9/udp/443/adp/2/p2p/12D3KooWNode"};
  dir.media_relay = true;
  auto directory = CollectDirectoryHopCandidates({dir});
  auto seeds =
      CollectSeedHopCandidates({"/ip4/1.2.3.4/tcp/443/p2p/12D3KooWCmqCKgBL47m25WzUgiAPayf3GqKiRosmPvAqp2MQUFYR"});
  auto ordered = OrderCircuitHops(contacts, directory, {}, seeds, true);
  ASSERT_EQ(ordered.size(), 3u);
  EXPECT_EQ(ordered[0].peer_id, "12D3KooWFriend");
  EXPECT_EQ(ordered[1].peer_id, "12D3KooWNode");
  EXPECT_EQ(ordered[1].affinity, MeshHopAffinity::DirectoryNode);
  EXPECT_EQ(ordered[2].affinity, MeshHopAffinity::OrgSeed);
}

TEST(MeshHopPolicyTest, BuildCircuitHopListSkipsSeedsWhenRequested) {
  MeshDirectoryNode dir;
  dir.peer_id = "12D3KooWNode";
  dir.multiaddrs = {"/ip4/9.9.9.9/udp/443/adp/2/p2p/12D3KooWNode"};
  auto hops = BuildCircuitHopList(
      {}, {dir}, {}, {"/ip4/1.2.3.4/tcp/443/p2p/12D3KooWCmqCKgBL47m25WzUgiAPayf3GqKiRosmPvAqp2MQUFYR"}, true, false);
  ASSERT_EQ(hops.size(), 1u);
  EXPECT_EQ(hops[0].affinity, MeshHopAffinity::DirectoryNode);
}

TEST(MeshHopPolicyTest, CircuitPreferContactsOffPutsSeedsFirst) {
  auto contacts = CollectContactHopCandidates({ContactRow("12D3KooWFriend")});
  auto seeds =
      CollectSeedHopCandidates({"/ip4/1.2.3.4/tcp/443/p2p/12D3KooWCmqCKgBL47m25WzUgiAPayf3GqKiRosmPvAqp2MQUFYR"});
  auto ordered = OrderCircuitHops(contacts, {}, {}, seeds, false);
  ASSERT_EQ(ordered.size(), 2u);
  EXPECT_EQ(ordered[0].affinity, MeshHopAffinity::OrgSeed);
  EXPECT_EQ(ordered[1].peer_id, "12D3KooWFriend");
}

TEST(MeshHopPolicyTest, CircuitOrdersDirectoryBeforeDhtBeforeSeed) {
  MeshDirectoryNode dir;
  dir.peer_id = "12D3KooWDir";
  dir.multiaddrs = {"/ip4/9.9.9.9/udp/443/adp/2/p2p/12D3KooWDir"};
  MeshDirectoryNode dht_node;
  dht_node.peer_id = "12D3KooWDht";
  dht_node.multiaddrs = {"/ip4/8.8.8.8/udp/443/adp/2/p2p/12D3KooWDht"};
  auto hops = BuildCircuitHopList({}, {dir}, {dht_node},
                                  {"/ip4/1.2.3.4/tcp/443/p2p/12D3KooWCmqCKgBL47m25WzUgiAPayf3GqKiRosmPvAqp2MQUFYR"},
                                  false, true);
  ASSERT_EQ(hops.size(), 3u);
  EXPECT_EQ(hops[0].affinity, MeshHopAffinity::DirectoryNode);
  EXPECT_EQ(hops[1].affinity, MeshHopAffinity::DhtDiscovered);
  EXPECT_EQ(hops[2].affinity, MeshHopAffinity::OrgSeed);
}

TEST(MeshHopPolicyTest, DirectoryHopPrefersGlobalIpv6Multiaddr) {
  MeshDirectoryNode node;
  node.peer_id = "12D3KooWDir";
  node.multiaddrs = {"/ip4/10.0.0.9/udp/443/adp/2/p2p/12D3KooWDir", "/ip6/2001:db8::5/udp/443/adp/2/p2p/12D3KooWDir"};
  auto hops = CollectDirectoryHopCandidates({node});
  ASSERT_EQ(hops.size(), 1u);
  EXPECT_EQ(hops[0].multiaddr.rfind("/ip6/", 0), 0u);
}

TEST(MeshHopPolicyTest, DhtHopCandidatesUseDhtDiscoveredAffinity) {
  MeshDirectoryNode node;
  node.peer_id = "12D3KooWDht";
  node.multiaddrs = {"/ip4/8.8.8.8/udp/443/adp/2/p2p/12D3KooWDht"};
  node.media_relay = true;
  auto dht = CollectDhtHopCandidates({node});
  ASSERT_EQ(dht.size(), 1u);
  EXPECT_EQ(dht[0].affinity, MeshHopAffinity::DhtDiscovered);
  EXPECT_TRUE(dht[0].advertises_media_relay);
}

// With trusted relays only, org seeds and Friendly contacts' nodes carry our traffic — not plain contacts, directory
// volunteers or DHT-discovered nodes.
TEST(MeshHopPolicyTest, TrustedRelaysAreOrgSeedsAndFriendlyContacts) {
  const std::string seed = "12D3KooWCmqCKgBL47m25WzUgiAPayf3GqKiRosmPvAqp2MQUFYR";
  const auto trusted = TrustedRelayPeerIds({"12D3KooWFriend"}, {"/ip4/3.208.41.58/udp/443/adp/2/p2p/" + seed});
  EXPECT_TRUE(trusted.contains(seed));
  EXPECT_TRUE(trusted.contains("12D3KooWFriend"));
  EXPECT_FALSE(trusted.contains("12D3KooWPlain"));

  std::vector<MeshHopCandidate> hops;
  for (const std::string& id :
       {std::string("12D3KooWPlain"), seed, std::string("12D3KooWVolunteer"), std::string("12D3KooWFriend")}) {
    MeshHopCandidate hop;
    hop.peer_id = id;
    hops.push_back(hop);
  }
  const auto kept = KeepTrustedRelays(hops, trusted);
  ASSERT_EQ(kept.size(), 2u);
  EXPECT_EQ(kept[0].peer_id, seed) << "order kept";
  EXPECT_EQ(kept[1].peer_id, "12D3KooWFriend");
}

// A public listing's container and LAN addresses are dropped when the node lists a public one.
TEST(MeshHopPolicyTest, DirectoryNodesKeepOnlyAddressesWorthDialling) {
  MeshDirectoryNode relay;
  relay.peer_id = "12D3KooWRelay";
  relay.multiaddrs = {"/ip4/172.17.0.2/udp/443/adp/2/p2p/12D3KooWRelay", "/ip6/fd00::2/udp/443/adp/2/p2p/12D3KooWRelay",
                      "/ip4/54.198.185.139/udp/443/adp/2/p2p/12D3KooWRelay",
                      "/dns4/relay.example/udp/443/adp/2/p2p/12D3KooWRelay"};
  MeshDirectoryNode lan;
  lan.peer_id = "12D3KooWLan";
  lan.multiaddrs = {"/ip4/192.168.1.5/udp/443/adp/2/p2p/12D3KooWLan"};
  const auto nodes = DirectoryNodesForDial({relay, lan});
  ASSERT_EQ(nodes.size(), 2u);
  EXPECT_EQ(nodes[0].multiaddrs, (std::vector<std::string>{relay.multiaddrs[2], relay.multiaddrs[3]}));
  EXPECT_EQ(nodes[1].multiaddrs, lan.multiaddrs) << "nothing else listed: kept";
}

// Only org seeds and listed circuit relays are rendezvous candidates — not a contact's phone, not a node the DHT knows
// without the capability.
TEST(MeshHopPolicyTest, OnlyCircuitRelaysAreRendezvousCandidates) {
  const std::string seed = "12D3KooWCmqCKgBL47m25WzUgiAPayf3GqKiRosmPvAqp2MQUFYR";
  MeshDirectoryNode relay;
  relay.peer_id = "12D3KooWRelay";
  relay.multiaddrs = {"/ip4/9.9.9.9/udp/443/adp/2/p2p/12D3KooWRelay"};
  relay.circuit_relay = true;
  MeshDirectoryNode dht_only;
  dht_only.peer_id = "12D3KooWStranger";
  dht_only.multiaddrs = {"/ip6/2001:db8::1/udp/443/adp/2/p2p/12D3KooWStranger"};
  MeshDirectoryNode friend_node = relay;
  friend_node.peer_id = "12D3KooWFriendNode";
  const std::vector<std::string> seeds = {"/ip4/1.2.3.4/udp/443/adp/2/p2p/" + seed};
  const auto hops = BuildCircuitHopList({ContactRow("12D3KooWPhone"), ContactRow("12D3KooWFriendNode")}, {relay},
                                        {dht_only, friend_node}, seeds, true, true);
  const auto kept = KeepCircuitRelays(hops, {relay}, {dht_only, friend_node}, seeds);
  std::vector<std::string> ids;
  for (const auto& hop : kept) {
    ids.push_back(hop.peer_id);
  }
  EXPECT_EQ(ids, (std::vector<std::string>{"12D3KooWFriendNode", "12D3KooWRelay", seed}))
      << "a contact that relays keeps its place first";
}

TEST(MeshHopPolicyTest, ProviderServeScopeMaskRequiresNode) {
  EXPECT_EQ(ProviderServeScopeMask(MeshReachabilityClass::OutboundOnly, false), 0u);
  EXPECT_EQ(ProviderServeScopeMask(MeshReachabilityClass::Reachable, true), kRelayScopeVolunteerServe);
}

} // namespace
} // namespace pp::mesh
