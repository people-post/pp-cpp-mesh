// A direct dial is cut for a peer's newer record only where none of the record's addresses can name the address it
// goes to (docs/PEER_REACH.md § 4.4).

#include "mesh/reach/DialCut.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace pp::mesh {
namespace {

const std::string kPeer = "12D3KooWDialCutPeer";

std::string At(const std::string& ip, const int port) {
  return "/ip4/" + ip + "/udp/" + std::to_string(port) + "/adp/2/p2p/" + kPeer;
}

TEST(DialCutTest, ACutNeedsEveryAddressToNameAnotherPlace) {
  const pp::adp::IpEndpoint dialled = pp::adp::IpEndpoint::V4(203, 0, 113, 7, 4001);
  EXPECT_TRUE(CutsDialTo(dialled, {At("198.51.100.1", 4001), At("203.0.113.7", 4002)})) << "another IP, another port";
  EXPECT_FALSE(CutsDialTo(dialled, {At("198.51.100.1", 4001), At("203.0.113.7", 4001)})) << "one names it";
  EXPECT_FALSE(CutsDialTo(dialled, {"/ip6/::ffff:203.0.113.7/udp/4001/adp/2/p2p/" + kPeer}))
      << "its IPv4-mapped form names it";
  EXPECT_FALSE(CutsDialTo(dialled, {At("198.51.100.1", 4001), "/dns4/peer.example/udp/4001/adp/2/p2p/" + kPeer}))
      << "a host name may name it";
  EXPECT_FALSE(CutsDialTo(dialled, {})) << "nothing registered";
  EXPECT_FALSE(CutsDialTo(dialled, {"not an address"})) << "nothing that parses";
}

TEST(DialCutTest, AnIpv4MappedDialIsReadAsItsIpv4Address) {
  std::array<uint8_t, 16> mapped{};
  mapped[10] = 0xff;
  mapped[11] = 0xff;
  mapped[12] = 203;
  mapped[13] = 0;
  mapped[14] = 113;
  mapped[15] = 7;
  const pp::adp::IpEndpoint dialled = pp::adp::IpEndpoint::V6(mapped, 4001);
  EXPECT_FALSE(CutsDialTo(dialled, {At("203.0.113.7", 4001)}));
  EXPECT_TRUE(CutsDialTo(dialled, {At("203.0.113.8", 4001)}));
}

} // namespace
} // namespace pp::mesh
