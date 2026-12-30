// Where a peer whose word came over a link is dialled (docs/DHT.md § 4.2): AddressOnLink, the one rule every way into
// the routing table, and an entry following its peer (§ 4.2b), takes the address by.
#include "mesh/dht/DhtNetwork.h"

#include "amp/link/AdpMultiaddr.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

const std::string kPeer = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";
const std::string kOther = "QmYyQSo1c1Ym7orWxLYvCrM2EmxFTANf8wXmmE7DWjhx5N";

pp::adp::IpEndpoint V4(const uint8_t a, const uint8_t b, const uint8_t c, const uint8_t d, const uint16_t port) {
  return pp::adp::IpEndpoint::V4(a, b, c, d, port);
}

std::string At(const pp::adp::IpEndpoint& endpoint, const std::string& peer = kPeer) {
  return pp::amp::FormatAdpMultiaddr(endpoint, peer).valueOr("");
}

pp::amp::LinkSnapshotEx Direct(const pp::adp::IpEndpoint& remote, const std::string& book = {}) {
  pp::amp::LinkSnapshotEx link;
  link.peer_id = kPeer;
  link.path_kind = pp::amp::LinkPathKind::Direct;
  link.remote = remote;
  link.base.multiaddr = book;
  return link;
}

TEST(DhtAddressOnLinkTest, TheRecordsFirstAddressOnTheLinksIpAtItsPort) {
  const pp::amp::LinkSnapshotEx link = Direct(V4(203, 0, 113, 7, 50000), At(V4(198, 51, 100, 1, 4001)));
  const std::vector<std::string> record = {At(V4(198, 51, 100, 1, 4001)), At(V4(203, 0, 113, 7, 4001)),
                                           At(V4(203, 0, 113, 7, 4002))};
  EXPECT_EQ(AddressOnLink(kPeer, link, &record), record[1]) << "the record's port, not the link's";
  // The dial book's on that IP at another port than the link's: the record's still.
  EXPECT_EQ(AddressOnLink(kPeer, Direct(V4(203, 0, 113, 7, 50000), At(V4(203, 0, 113, 7, 4009))), &record), record[1]);
}

TEST(DhtAddressOnLinkTest, TheDialBooksAddressWhenItIsTheLinksOwnEndpoint) {
  // Dialled there and answered there: the port too is where the peer was reached, whatever its record names there.
  const std::string book = At(V4(203, 0, 113, 7, 4001));
  const std::vector<std::string> record = {At(V4(203, 0, 113, 7, 4002))};
  EXPECT_EQ(AddressOnLink(kPeer, Direct(V4(203, 0, 113, 7, 4001), book), &record), book);
}

TEST(DhtAddressOnLinkTest, TheDialBooksAddressAtAnotherPortOfTheLinksIpIsNoAddress) {
  // The book names the link's IP but not the endpoint the link is at: no address, with or without a record held.
  const std::string book = At(V4(203, 0, 113, 7, 4001));
  const std::vector<std::string> elsewhere = {At(V4(198, 51, 100, 1, 4001))};
  EXPECT_EQ(AddressOnLink(kPeer, Direct(V4(203, 0, 113, 7, 50000), book), &elsewhere), "");
  EXPECT_EQ(AddressOnLink(kPeer, Direct(V4(203, 0, 113, 7, 50000), book), nullptr), "") << "no record held";
}

TEST(DhtAddressOnLinkTest, NoneOnTheLinksIpIsNoAddress) {
  // The record and the book name only other IPs (another /24, and one in the same /24).
  const std::vector<std::string> record = {At(V4(198, 51, 100, 1, 4001)), At(V4(203, 0, 113, 8, 4001))};
  EXPECT_EQ(AddressOnLink(kPeer, Direct(V4(203, 0, 113, 7, 4001), At(V4(192, 0, 2, 1, 4001))), &record), "");
  EXPECT_EQ(AddressOnLink(kPeer, Direct(V4(203, 0, 113, 7, 4001)), nullptr), "");
  // An address on that IP naming another peer, or a hostname.
  const std::vector<std::string> other = {At(V4(203, 0, 113, 7, 4001), kOther)};
  EXPECT_EQ(AddressOnLink(kPeer, Direct(V4(203, 0, 113, 7, 4001), other[0]), &other), "");
  const std::vector<std::string> named = {"/dns4/203.0.113.7/udp/4001/adp/" + pp::amp::AdpMultiaddrVersionToken() +
                                          "/p2p/" + kPeer};
  EXPECT_EQ(AddressOnLink(kPeer, Direct(V4(203, 0, 113, 7, 4001), named[0]), &named), "");
  // The same bytes in the other family: an IPv6 link from the bytes of an IPv4 address the record names.
  pp::adp::IpEndpoint v6;
  v6.family = pp::adp::IpEndpoint::Family::V6;
  v6.addr = {203, 0, 113, 7};
  v6.port = 4001;
  const std::vector<std::string> v4 = {At(V4(203, 0, 113, 7, 4001))};
  EXPECT_EQ(AddressOnLink(kPeer, Direct(v6, v4[0]), &v4), "");
}

TEST(DhtAddressOnLinkTest, ARecordThatNamesNoAddressGivesNone) {
  // It publishes relays only: nowhere to dial it, wherever the dial book or its link says.
  const std::vector<std::string> relays_only;
  EXPECT_EQ(AddressOnLink(kPeer, Direct(V4(203, 0, 113, 7, 4001), At(V4(203, 0, 113, 7, 4001))), &relays_only), "");
}

TEST(DhtAddressOnLinkTest, ALinkOfAnotherPeerOrACarriedLinkGivesNone) {
  const std::vector<std::string> on_ip = {At(V4(203, 0, 113, 7, 4001))};
  pp::amp::LinkSnapshotEx other = Direct(V4(203, 0, 113, 7, 4001), on_ip[0]);
  other.peer_id = kOther;
  EXPECT_EQ(AddressOnLink(kPeer, other, &on_ip), "");
  EXPECT_EQ(AddressOnLink("", Direct(V4(203, 0, 113, 7, 4001), on_ip[0]), &on_ip), "");
  // A carried link: the remote under it is the relay's, never the peer's.
  pp::amp::LinkSnapshotEx carried;
  carried.peer_id = kPeer;
  carried.path_kind = pp::amp::LinkPathKind::Carrier;
  carried.carrier_remote = V4(203, 0, 113, 7, 4001);
  carried.remote = V4(203, 0, 113, 7, 4001);
  carried.base.multiaddr = on_ip[0];
  EXPECT_EQ(AddressOnLink(kPeer, carried, &on_ip), "");
  EXPECT_EQ(AddressOnLink(kPeer, pp::amp::LinkSnapshotEx{}, &on_ip), "");
}

} // namespace
} // namespace pp::mesh
