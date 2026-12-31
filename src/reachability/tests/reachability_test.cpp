#include "mesh/reachability/Reachability.h"

#include "amp/link/AdpMultiaddr.h"
#include "mesh/reachability/AmpObservedAddrs.h"

#include <gtest/gtest.h>

#include <algorithm>

TEST(ReachabilityTest, PrivateIpv4Classification) {
  EXPECT_TRUE(pp::mesh::IsPrivateIpv4("10.0.0.1"));
  EXPECT_TRUE(pp::mesh::IsPrivateIpv4("192.168.1.4"));
  EXPECT_TRUE(pp::mesh::IsPrivateIpv4("172.16.0.1"));
  EXPECT_FALSE(pp::mesh::IsPublicIpv4("10.0.0.1"));
  EXPECT_TRUE(pp::mesh::IsPublicIpv4("8.8.8.8"));
}

TEST(ReachabilityTest, ClassifyReachabilitySignals) {
  pp::mesh::ReachabilitySignals blocked;
  blocked.seed_dial_ok = false;
  EXPECT_EQ(pp::mesh::ClassifyReachability(blocked), pp::mesh::ReachabilityStatus::Blocked);

  pp::mesh::ReachabilitySignals reachable;
  reachable.seed_dial_ok = true;
  reachable.dial_back_ok = true;
  EXPECT_EQ(pp::mesh::ClassifyReachability(reachable), pp::mesh::ReachabilityStatus::Reachable);

  pp::mesh::ReachabilitySignals outbound;
  outbound.seed_dial_ok = true;
  outbound.dial_back_ok = false;
  EXPECT_EQ(pp::mesh::ClassifyReachability(outbound), pp::mesh::ReachabilityStatus::OutboundOnly);
}

TEST(ReachabilityTest, BuildAmpProbeTargetsIncludesPeerId) {
  const auto targets = pp::mesh::BuildAmpReachabilityProbeTargets("/ip4/0.0.0.0/udp/18517/adp/2", "12D3KooWTest", "");
  ASSERT_FALSE(targets.empty());
  EXPECT_NE(targets.back().find("/p2p/12D3KooWTest"), std::string::npos);
}

TEST(ReachabilityTest, ProbeTargetsPutAdvertisedPublicIpv4First) {
  const auto targets = pp::mesh::BuildAmpReachabilityProbeTargets("/ip6/::/udp/443/adp/2", "12D3KooWTest", "",
                                                                  {"/ip4/203.0.113.7/udp/443/adp/2/p2p/12D3KooWTest"});
  // NICs of the test host may add targets of their own; the advertised one must still precede the wildcard.
  const auto advertised = std::find(targets.begin(), targets.end(), "/ip4/203.0.113.7/udp/443/adp/2/p2p/12D3KooWTest");
  ASSERT_NE(advertised, targets.end());
  EXPECT_LT(advertised, targets.end() - 1);
  EXPECT_EQ(targets.back(), "/ip6/::/udp/443/adp/2/p2p/12D3KooWTest");
}

TEST(ReachabilityTest, ProbeTargetsAddPeerIdToAdvertised) {
  const auto targets = pp::mesh::BuildAmpReachabilityProbeTargets("/ip6/::/udp/443/adp/2", "12D3KooWTest", "",
                                                                  {"/ip4/203.0.113.7/udp/443/adp/2"});
  EXPECT_NE(std::find(targets.begin(), targets.end(), "/ip4/203.0.113.7/udp/443/adp/2/p2p/12D3KooWTest"),
            targets.end());
}

TEST(ReachabilityTest, ProbeTargetsWithoutAdvertisedKeepWildcardListen) {
  const auto with_empty =
      pp::mesh::BuildAmpReachabilityProbeTargets("/ip4/0.0.0.0/udp/18517/adp/2", "12D3KooWTest", "", {});
  const auto without = pp::mesh::BuildAmpReachabilityProbeTargets("/ip4/0.0.0.0/udp/18517/adp/2", "12D3KooWTest", "");
  EXPECT_EQ(with_empty, without);
  ASSERT_FALSE(without.empty());
  EXPECT_EQ(without.back(), "/ip4/0.0.0.0/udp/18517/adp/2/p2p/12D3KooWTest");
}

TEST(ReachabilityTest, ProbeTargetsIgnoreWildcardLoopbackAndPrivateAdvertised) {
  const auto baseline = pp::mesh::BuildAmpReachabilityProbeTargets("/ip6/::/udp/443/adp/2", "12D3KooWTest", "");
  const auto targets = pp::mesh::BuildAmpReachabilityProbeTargets(
      "/ip6/::/udp/443/adp/2", "12D3KooWTest", "",
      {"/ip4/0.0.0.0/udp/443/adp/2", "/ip4/127.0.0.1/udp/443/adp/2", "/ip4/10.0.0.5/udp/443/adp/2",
       "/ip4/192.168.1.4/udp/443/adp/2", "/ip6/::/udp/443/adp/2", "/ip6/fe80::1/udp/443/adp/2", "not-a-multiaddr"});
  EXPECT_EQ(targets, baseline);
}

TEST(ReachabilityTest, ProbeTargetsDedupeAdvertised) {
  const auto targets = pp::mesh::BuildAmpReachabilityProbeTargets(
      "/ip6/::/udp/443/adp/2", "12D3KooWTest", "",
      {"/ip4/203.0.113.7/udp/443/adp/2", "/ip4/203.0.113.7/udp/443/adp/2/p2p/12D3KooWTest"});
  EXPECT_EQ(std::count(targets.begin(), targets.end(), "/ip4/203.0.113.7/udp/443/adp/2/p2p/12D3KooWTest"), 1);
}

TEST(ReachabilityTest, ObservedHostProbeTargetUsesListenPort) {
  const auto target = pp::mesh::BuildObservedHostProbeTarget("/ip4/198.51.100.9/udp/50123/adp/2/p2p/seed",
                                                             "/ip6/::/udp/443/adp/2", "12D3KooWTest");
  EXPECT_EQ(target.rfind("/ip4/198.51.100.9/udp/443/adp/", 0), 0u);
  EXPECT_NE(target.find("/p2p/12D3KooWTest"), std::string::npos);
}

TEST(ReachabilityTest, ObservedHostProbeTargetRejectsNonPublicOrPortless) {
  EXPECT_TRUE(
      pp::mesh::BuildObservedHostProbeTarget("/ip4/10.0.0.5/udp/50123/adp/2", "/ip6/::/udp/443/adp/2", "p").empty());
  EXPECT_TRUE(pp::mesh::BuildObservedHostProbeTarget("", "/ip6/::/udp/443/adp/2", "p").empty());
  EXPECT_TRUE(
      pp::mesh::BuildObservedHostProbeTarget("/ip4/198.51.100.9/udp/50123/adp/2", "/ip6/::/adp/2", "p").empty());
}

TEST(ReachabilityTest, SkipUpnpForPublicListen) {
  EXPECT_TRUE(pp::mesh::ShouldSkipUpnpForListen("/ip4/203.0.113.10/udp/443/adp/2"));
  EXPECT_FALSE(pp::mesh::ShouldSkipUpnpForListen("/ip4/0.0.0.0/udp/18517/adp/2"));
}

TEST(ReachabilityTest, UndialableLanAndVirtualIfaceHelpers) {
  EXPECT_TRUE(pp::mesh::IsLikelyUndialableLanIpv4("192.168.122.1"));
  EXPECT_TRUE(pp::mesh::IsLikelyUndialableLanIpv4("192.168.122.50"));
  EXPECT_FALSE(pp::mesh::IsLikelyUndialableLanIpv4("192.168.1.152"));
  EXPECT_FALSE(pp::mesh::IsLikelyUndialableLanIpv4("192.168.1.122"));
  EXPECT_TRUE(pp::mesh::IsVirtualLanIfaceName("virbr0"));
  EXPECT_TRUE(pp::mesh::IsVirtualLanIfaceName("docker0"));
  EXPECT_TRUE(pp::mesh::IsVirtualLanIfaceName("vethabc123"));
  EXPECT_FALSE(pp::mesh::IsVirtualLanIfaceName("enp9s0"));
  EXPECT_FALSE(pp::mesh::IsVirtualLanIfaceName("wlan0"));
}

TEST(ReachabilityTest, BuildAmpLanAdvertisedAddrsExpandsWildcardOrKeepsConcrete) {
  const auto concrete =
      pp::mesh::BuildAmpLanAdvertisedAddrs("/ip4/192.168.1.50/udp/19001/adp/2/p2p/12D3KooWTest", "12D3KooWTest");
  // May be empty on hosts without dialable LAN ifaces; concrete host still returned when no iface list.
  if (!concrete.empty()) {
    EXPECT_NE(concrete.front().find("/udp/19001/adp/2/p2p/"), std::string::npos);
  }

  const auto wildcard =
      pp::mesh::BuildAmpLanAdvertisedAddrs("/ip4/0.0.0.0/udp/19001/adp/2/p2p/12D3KooWTest", "12D3KooWTest");
  for (const std::string& ma : wildcard) {
    EXPECT_EQ(ma.find("/ip4/0.0.0.0/"), std::string::npos);
    EXPECT_NE(ma.find("/udp/19001/adp/2/p2p/12D3KooWTest"), std::string::npos);
  }
}

TEST(ReachabilityTest, RankAmpDialMultiaddrsPrefersGlobalIpv6OverPrivateIpv4) {
  const std::string v6 = "/ip6/2001:db8::1/udp/19001/adp/2/p2p/12D3KooWTest";
  const std::string pub4 = "/ip4/203.0.113.10/udp/19001/adp/2/p2p/12D3KooWTest";
  const std::string lan4 = "/ip4/192.168.1.50/udp/19001/adp/2/p2p/12D3KooWTest";
  EXPECT_LT(pp::mesh::AmpDialMultiaddrRank(v6), pp::mesh::AmpDialMultiaddrRank(pub4));
  EXPECT_LT(pp::mesh::AmpDialMultiaddrRank(pub4), pp::mesh::AmpDialMultiaddrRank(lan4));

  const auto ranked = pp::mesh::RankAmpDialMultiaddrs({lan4, pub4, v6});
  ASSERT_EQ(ranked.size(), 3u);
  EXPECT_EQ(ranked[0], v6);
  EXPECT_EQ(ranked[1], pub4);
  EXPECT_EQ(ranked[2], lan4);
}

TEST(ReachabilityTest, RankAmpDialMultiaddrsPrefersSameSubnetLanOverGlobalIpv6) {
  const std::string v6 = "/ip6/2001:db8::1/udp/19001/adp/2/p2p/12D3KooWTest";
  const std::string pub4 = "/ip4/203.0.113.10/udp/19001/adp/2/p2p/12D3KooWTest";
  const std::string same_lan = "/ip4/192.168.0.109/udp/19001/adp/2/p2p/12D3KooWTest";
  const std::string other_lan = "/ip4/10.68.189.3/udp/19001/adp/2/p2p/12D3KooWTest";
  pp::mesh::AmpDialLocalContext ctx;
  ctx.lan_ipv4_hosts = {"192.168.0.105"};
  ctx.has_global_ipv6 = true;

  const auto ranked = pp::mesh::RankAmpDialMultiaddrs({other_lan, v6, pub4, same_lan}, ctx);
  ASSERT_EQ(ranked.size(), 4u);
  EXPECT_EQ(ranked[0], same_lan); // peer on our /24 beats everything else
  EXPECT_EQ(ranked[1], v6);
  EXPECT_EQ(ranked[2], pub4);
  EXPECT_EQ(ranked[3], other_lan);
}

TEST(ReachabilityTest, RankAmpDialMultiaddrsDemotesIpv6WhenLocalHasNoGlobalIpv6) {
  const std::string v6 = "/ip6/2001:db8::1/udp/19001/adp/2/p2p/12D3KooWTest";
  const std::string pub4 = "/ip4/203.0.113.10/udp/19001/adp/2/p2p/12D3KooWTest";
  const std::string lan4 = "/ip4/192.168.1.50/udp/19001/adp/2/p2p/12D3KooWTest";
  pp::mesh::AmpDialLocalContext ctx;
  ctx.has_global_ipv6 = false; // v4-only socket cannot send to /ip6 at all

  const auto ranked = pp::mesh::RankAmpDialMultiaddrs({lan4, v6, pub4}, ctx);
  ASSERT_EQ(ranked.size(), 3u);
  EXPECT_EQ(ranked[0], pub4);
  EXPECT_EQ(ranked[1], lan4);
  EXPECT_EQ(ranked[2], v6);
}

TEST(ReachabilityTest, LinkLocalIpv4IsUndialable) {
  EXPECT_TRUE(pp::mesh::IsLikelyUndialableLanIpv4("169.254.75.55"));
  EXPECT_TRUE(pp::mesh::IsLikelyUndialableLanIpv4("169.254.116.242"));
  EXPECT_FALSE(pp::mesh::IsLikelyUndialableLanIpv4("192.168.0.105"));
  EXPECT_FALSE(pp::mesh::IsLikelyUndialableLanIpv4("10.68.189.3"));
}

TEST(ReachabilityTest, BuildAmpGlobalIpv6AdvertisedAddrsFromHosts) {
  const auto addrs = pp::mesh::BuildAmpGlobalIpv6AdvertisedAddrs(
      "/ip4/0.0.0.0/udp/19001/adp/2/p2p/12D3KooWTest", "12D3KooWTest", {"2001:db8::10", "fe80::1", "fd12::1", "::1"});
  ASSERT_EQ(addrs.size(), 1u);
  EXPECT_NE(addrs.front().find("/ip6/"), std::string::npos);
  EXPECT_NE(addrs.front().find("2001:db8::10"), std::string::npos);
  EXPECT_NE(addrs.front().find("/udp/19001/adp/2/p2p/12D3KooWTest"), std::string::npos);
}

TEST(ReachabilityTest, ReachableViaIpv6ContractUsesDialBackPlusGlobalIpv6) {
  // Product chrome: Reachable + has_global_ipv6 + dial_back_ok => "Reachable via IPv6".
  pp::mesh::ReachabilitySignals signals;
  signals.seed_dial_ok = true;
  signals.dial_back_ok = true;
  signals.has_global_ipv6 = true;
  EXPECT_EQ(pp::mesh::ClassifyReachability(signals), pp::mesh::ReachabilityStatus::Reachable);
  EXPECT_TRUE(signals.has_global_ipv6);
  EXPECT_TRUE(signals.dial_back_ok);

  pp::mesh::ReachabilitySignals outbound_only_v6;
  outbound_only_v6.seed_dial_ok = true;
  outbound_only_v6.dial_back_ok = false;
  outbound_only_v6.has_global_ipv6 = true;
  EXPECT_EQ(pp::mesh::ClassifyReachability(outbound_only_v6), pp::mesh::ReachabilityStatus::OutboundOnly);
}

TEST(ReachabilityTest, IsGlobalIpv6FiltersLinkLocalAndUla) {
  EXPECT_TRUE(pp::mesh::IsGlobalIpv6("2001:db8::1"));
  EXPECT_FALSE(pp::mesh::IsGlobalIpv6("fe80::1"));
  EXPECT_FALSE(pp::mesh::IsGlobalIpv6("fd12::1"));
  EXPECT_FALSE(pp::mesh::IsGlobalIpv6("::1"));
  EXPECT_FALSE(pp::mesh::IsGlobalIpv6("192.168.1.1"));
}

TEST(ReachabilityTest, SkipUpnpForGlobalIpv6Listen) {
  EXPECT_TRUE(pp::mesh::ShouldSkipUpnpForListen("/ip6/2001:db8::10/udp/18517/adp/2"));
  EXPECT_FALSE(pp::mesh::ShouldSkipUpnpForListen("/ip6/::/udp/18517/adp/2"));
  EXPECT_FALSE(pp::mesh::ShouldSkipUpnpForListen("/ip6/fe80::1/udp/18517/adp/2"));
}

namespace {

pp::mesh::ReachabilitySignals Answered() {
  pp::mesh::ReachabilitySignals signals;
  signals.seed_dial_ok = true;
  return signals;
}

pp::mesh::ReachabilitySignals TriedMapping() {
  auto signals = Answered();
  signals.mapping.tried = true;
  return signals;
}

} // namespace

TEST(ReachVerdictTest, NoProbeAnswerIsUnreachable) {
  const auto verdict = pp::mesh::ClassifyReachVerdict({});
  EXPECT_EQ(verdict.path, pp::mesh::ReachPath::Unreachable);
  EXPECT_EQ(verdict.reason, pp::mesh::ReachReason::ProbeUnanswered);
  EXPECT_STREQ(pp::mesh::ReachReasonKey(verdict.reason), "probe_unanswered");
}

TEST(ReachVerdictTest, DialBackToOwnAddressIsDirectToMappedIsMapped) {
  auto signals = Answered();
  signals.dial_back_ok = true;
  signals.dial_back_dialed = "/ip4/8.8.8.8/udp/4001/adp/2/p2p/A";
  auto verdict = pp::mesh::ClassifyReachVerdict(signals);
  EXPECT_EQ(verdict.path, pp::mesh::ReachPath::Direct);
  EXPECT_EQ(verdict.address, signals.dial_back_dialed);
  EXPECT_EQ(verdict.reason, pp::mesh::ReachReason::None);

  signals.dial_back_via_mapping = true;
  verdict = pp::mesh::ClassifyReachVerdict(signals);
  EXPECT_EQ(verdict.path, pp::mesh::ReachPath::Mapped);
  EXPECT_STREQ(pp::mesh::ReachPathKey(verdict.path), "mapped");
}

TEST(ReachVerdictTest, ReasonsShortOfMapped) {
  using pp::mesh::ReachReason;
  // Mapping off: unreachable, no reason to name.
  EXPECT_EQ(pp::mesh::ClassifyReachVerdict(Answered()).reason, ReachReason::None);

  auto silent = TriedMapping();
  EXPECT_EQ(pp::mesh::ClassifyReachVerdict(silent).reason, ReachReason::NoRouterProtocol);

  auto refused = TriedMapping();
  refused.mapping.refused = true;
  EXPECT_EQ(pp::mesh::ClassifyReachVerdict(refused).reason, ReachReason::MappingRefused);

  auto behind_router = TriedMapping();
  behind_router.mapping.protocol = pp::mesh::RouterMappingProtocol::Pcp;
  behind_router.mapping.external_ip = "192.168.0.7";
  EXPECT_EQ(pp::mesh::ClassifyReachVerdict(behind_router).reason, ReachReason::DoubleNat);

  auto carrier = TriedMapping();
  carrier.mapping.refused = true; // a refusal that told its external address still names the carrier NAT
  carrier.mapping.external_ip = "100.72.1.9";
  EXPECT_EQ(pp::mesh::ClassifyReachVerdict(carrier).reason, ReachReason::CarrierNat);

  auto unanswered_mapping = TriedMapping();
  unanswered_mapping.mapping.protocol = pp::mesh::RouterMappingProtocol::Upnp;
  unanswered_mapping.mapping.external_ip = "8.8.4.4";
  const auto verdict = pp::mesh::ClassifyReachVerdict(unanswered_mapping);
  EXPECT_EQ(verdict.path, pp::mesh::ReachPath::Unreachable);
  EXPECT_EQ(verdict.reason, ReachReason::DoubleNat);
}

// HR008's cost: a forward made by hand (or a full-cone NAT) the seed got through is named, with its remedy.
TEST(ReachVerdictTest, AnUnprovenDialBackIsNamedForwardUnverified) {
  using pp::mesh::ReachReason;
  auto off = Answered();
  off.dial_back_unproven = true;
  EXPECT_EQ(pp::mesh::ClassifyReachVerdict(off).reason, ReachReason::ForwardUnverified);
  EXPECT_STREQ(pp::mesh::ReachReasonKey(ReachReason::ForwardUnverified), "forward_unverified");

  auto no_protocol = TriedMapping();
  no_protocol.dial_back_unproven = true;
  EXPECT_EQ(pp::mesh::ClassifyReachVerdict(no_protocol).reason, ReachReason::ForwardUnverified);

  auto behind_router = TriedMapping(); // what the router said still comes first
  behind_router.dial_back_unproven = true;
  behind_router.mapping.protocol = pp::mesh::RouterMappingProtocol::Pcp;
  behind_router.mapping.external_ip = "10.0.0.7";
  EXPECT_EQ(pp::mesh::ClassifyReachVerdict(behind_router).reason, ReachReason::DoubleNat);
}

// HR004: short of direct and mapped, a parked host is relayed — its relays (at most four) and why no rung above held.
TEST(ReachVerdictTest, TheRelayedRungNamesWhereTheHostIsParked) {
  using pp::mesh::ReachPath;
  using pp::mesh::ReachReason;
  pp::mesh::ReachVerdict climbed;
  climbed.path = ReachPath::Unreachable;
  climbed.reason = ReachReason::DoubleNat;

  pp::mesh::RelayParkSignals park;
  park.relays = {"R1", "R2", "R3", "R4", "R5"};
  const auto relayed = pp::mesh::WithRelayedRung(climbed, park);
  EXPECT_EQ(relayed.path, ReachPath::Relayed);
  EXPECT_EQ(relayed.relays, (std::vector<std::string>{"R1", "R2", "R3", "R4"}));
  EXPECT_EQ(relayed.reason, ReachReason::DoubleNat);

  // Parked nowhere: unreachable still; after a park round, because no node would have it.
  pp::mesh::RelayParkSignals none;
  EXPECT_EQ(pp::mesh::WithRelayedRung(climbed, none).reason, ReachReason::DoubleNat);
  none.tried = true;
  const auto unparked = pp::mesh::WithRelayedRung(climbed, none);
  EXPECT_EQ(unparked.path, ReachPath::Unreachable);
  EXPECT_EQ(unparked.reason, ReachReason::NoPublicNode);
  climbed.reason = ReachReason::ProbeUnanswered; // no node answered at all: that stays the reason
  EXPECT_EQ(pp::mesh::WithRelayedRung(climbed, none).reason, ReachReason::ProbeUnanswered);

  // A rung above holds, or no climb has ended: the park changes nothing.
  pp::mesh::ReachVerdict mapped;
  mapped.path = ReachPath::Mapped;
  mapped.address = "/ip4/203.0.113.7/udp/4001";
  const auto still_mapped = pp::mesh::WithRelayedRung(mapped, park);
  EXPECT_EQ(still_mapped.path, ReachPath::Mapped);
  EXPECT_TRUE(still_mapped.relays.empty());
  EXPECT_EQ(pp::mesh::WithRelayedRung(pp::mesh::ReachVerdict{}, park).path, ReachPath::Unknown);
}

TEST(ReachVerdictTest, CarrierNatRange) {
  EXPECT_TRUE(pp::mesh::IsCarrierNatIpv4("100.64.0.1"));
  EXPECT_TRUE(pp::mesh::IsCarrierNatIpv4("100.127.255.254"));
  EXPECT_FALSE(pp::mesh::IsCarrierNatIpv4("100.128.0.1"));
  EXPECT_FALSE(pp::mesh::IsCarrierNatIpv4("100.63.255.255"));
  EXPECT_FALSE(pp::mesh::IsCarrierNatIpv4("not an address"));
}

// The seed's dial-back to the endpoint it already talks to passes the host's own NAT: no proof (HR001, HR002).
TEST(ReachVerdictTest, DialBackToTheSeedFlowIsNoProof) {
  pp::mesh::ReachabilitySignals signals;
  signals.dial_back_ok = true;
  signals.dial_back_dialed = "/ip4/11.0.0.2/udp/4001/adp/2/p2p/A";
  signals.dial_back_observed = "/ip4/11.0.0.2/udp/4001/adp/2/p2p/A";
  EXPECT_FALSE(pp::mesh::DialBackProvesReach(signals, /*host_has_public_ipv4=*/false, {}));
  EXPECT_TRUE(pp::mesh::DialBackProvesReach(signals, /*host_has_public_ipv4=*/true, {}));       // no NAT in front
  EXPECT_TRUE(pp::mesh::DialBackProvesReach(signals, false, {"/ip4/11.0.0.2/udp/4001/adp/2"})); // configured

  signals.dial_back_dialed = "/ip4/11.0.0.2/udp/4002/adp/2/p2p/A"; // a mapping on another port: tested
  EXPECT_TRUE(pp::mesh::DialBackProvesReach(signals, false, {}));
  signals.dial_back_ok = false;
  EXPECT_FALSE(pp::mesh::DialBackProvesReach(signals, true, {}));
}

// A global IPv6 address is no exemption: a home router's IPv6 firewall may let the seed's address in on any port once
// the host has talked to it (RFC 6092), so a pass at the host's own flow to the seed proves nothing there either. Only
// a public IPv4 address on the host's interface is trusted that way; if that ever reaches IPv6, the verdict needs a
// probe from another address (home-reach HR008, 2026-12-19 update).
TEST(ReachVerdictTest, AGlobalIpv6AddressIsNoExemptionFromTheSeedFlowRule) {
  pp::mesh::ReachabilitySignals signals;
  signals.dial_back_ok = true;
  signals.dial_back_dialed = "/ip6/2001:db8:1::10/udp/4001/adp/2/p2p/A";
  signals.dial_back_observed = "/ip6/2001:db8:1::10/udp/4001/adp/2/p2p/A";
  EXPECT_FALSE(pp::mesh::DialBackProvesReach(signals, /*host_has_public_ipv4=*/false, {}));
  // Another of its addresses (a stable one while the flow uses a temporary one): no state there, a pass is reach.
  signals.dial_back_dialed = "/ip6/2001:db8:1::20/udp/4001/adp/2/p2p/A";
  EXPECT_TRUE(pp::mesh::DialBackProvesReach(signals, false, {}));
}

// A listen address at the socket's new port, for each form a host holds: an IPv4 address or wildcard, an IPv6 address
// or wildcard (a dual-stack socket's). The host and PeerId stay; a hostname or a non-ADP address gives nothing.
TEST(ReachabilityTest, AnAdpListenAddressTakesAnotherPortInEveryForm) {
  const std::string peer = "/p2p/12D3KooWObservedPeer";
  const auto at = [&](const std::string& host, uint16_t port) { return host + pp::amp::AdpUdpSegment(port) + peer; };
  for (const std::string host : {"/ip4/10.0.0.9", "/ip4/0.0.0.0", "/ip6/::1", "/ip6/2001:db8::5", "/ip6/::"}) {
    const auto moved = pp::mesh::AdpListenAtPort(at(host, 1000), 1001);
    ASSERT_TRUE(moved.has_value()) << host;
    EXPECT_EQ(*moved, at(host, 1001));
  }
  EXPECT_FALSE(pp::mesh::AdpListenAtPort(at("/dns4/relay.example", 1000), 1001).has_value());
  EXPECT_FALSE(pp::mesh::AdpListenAtPort("/ip4/10.0.0.9/tcp/1000" + peer, 1001).has_value());
  EXPECT_FALSE(pp::mesh::AdpListenAtPort("", 1001).has_value());
  EXPECT_FALSE(pp::mesh::AdpListenAtPort(at("/ip4/10.0.0.9", 1000), 0).has_value()) << "no port to name";

  // A dual-stack wildcard: every address the host builds from it to advertise (its IPv4 and IPv6 ones) names the new
  // port.
  const auto moved = pp::mesh::AdpListenAtPort(at("/ip6/::", 1000), 1001);
  ASSERT_TRUE(moved.has_value());
  for (const std::string& ma :
       pp::mesh::CollectAmpObservedAddrs(*moved, "12D3KooWObservedPeer", {}).MergedForAdvertise()) {
    EXPECT_NE(ma.find("/udp/1001/"), std::string::npos) << ma;
  }
}
