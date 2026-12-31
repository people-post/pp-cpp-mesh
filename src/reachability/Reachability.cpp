#include "mesh/reachability/Reachability.h"

#include "mesh/types/RelayNames.h"
#include "mesh/reachability/NetIfSnapshot.h"
#include "mesh/reachability/ReachabilityNetIf.h"
#include "amp/link/AdpMultiaddr.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <optional>
#include <sstream>

namespace pp::mesh {

namespace {

bool ParseIpv4Octets(const std::string& ip, std::array<int, 4>& out) {
  std::istringstream ss(ip);
  std::string part;
  for (int i = 0; i < 4; ++i) {
    if (!std::getline(ss, part, '.') || part.empty()) {
      return false;
    }
    char* end = nullptr;
    const long v = std::strtol(part.c_str(), &end, 10);
    if (end == part.c_str() || v < 0 || v > 255) {
      return false;
    }
    out[static_cast<size_t>(i)] = static_cast<int>(v);
  }
  return !std::getline(ss, part, '.');
}

std::string EnsurePeerIdSuffix(std::string multiaddr, const std::string& peer_id) {
  if (peer_id.empty() || multiaddr.find("/p2p/") != std::string::npos) {
    return multiaddr;
  }
  if (multiaddr.empty() || multiaddr.back() != '/') {
    multiaddr += "/p2p/" + peer_id;
  } else {
    multiaddr += "p2p/" + peer_id;
  }
  return multiaddr;
}

void AppendUnique(std::vector<std::string>& out, const std::string& value) {
  if (value.empty()) {
    return;
  }
  if (std::find(out.begin(), out.end(), value) == out.end()) {
    out.push_back(value);
  }
}

} // namespace

std::optional<int> UdpPortFromMultiaddr(const std::string& multiaddr) {
  const std::string marker = "/udp/";
  const auto pos = multiaddr.find(marker);
  if (pos == std::string::npos) {
    return std::nullopt;
  }
  size_t i = pos + marker.size();
  if (i >= multiaddr.size() || !std::isdigit(static_cast<unsigned char>(multiaddr[i]))) {
    return std::nullopt;
  }
  char* end = nullptr;
  const long port = std::strtol(multiaddr.c_str() + static_cast<std::ptrdiff_t>(i), &end, 10);
  if (end == multiaddr.c_str() + static_cast<std::ptrdiff_t>(i) || port < 0 || port > 65535) {
    return std::nullopt;
  }
  return static_cast<int>(port);
}

std::optional<std::string> AdpListenAtPort(const std::string& listen_multiaddr, const uint16_t port) {
  if (port == 0) {
    return std::nullopt; // no port to name
  }
  auto parsed = pp::amp::ParseAdpMultiaddr(listen_multiaddr);
  if (!parsed || parsed->IsHostname()) {
    return std::nullopt;
  }
  parsed->endpoint.port = port;
  auto moved = pp::amp::FormatAdpMultiaddr(parsed->endpoint, parsed->peer_id);
  return moved ? std::optional<std::string>(std::move(*moved)) : std::nullopt;
}

const char* ReachabilityStatusKey(ReachabilityStatus status) {
  switch (status) {
    case ReachabilityStatus::Checking:
      return "checking";
    case ReachabilityStatus::Reachable:
      return "reachable";
    case ReachabilityStatus::OutboundOnly:
      return "outbound_only";
    case ReachabilityStatus::Blocked:
      return "blocked";
    case ReachabilityStatus::Unknown:
    default:
      return "unknown";
  }
}

const char* ReachabilityHelpKey(ReachabilityStatus status) {
  switch (status) {
    case ReachabilityStatus::OutboundOnly:
      return "outbound_only";
    case ReachabilityStatus::Blocked:
      return "blocked";
    case ReachabilityStatus::Reachable:
      return "reachable";
    default:
      return "";
  }
}

ReachabilityStatus ClassifyReachability(const ReachabilitySignals& signals) {
  if (!signals.seed_dial_ok) {
    return ReachabilityStatus::Blocked;
  }
  if (signals.dial_back_ok) {
    return ReachabilityStatus::Reachable;
  }
  return ReachabilityStatus::OutboundOnly;
}

ReachVerdict ClassifyReachVerdict(const ReachabilitySignals& signals) {
  ReachVerdict verdict;
  if (!signals.seed_dial_ok) {
    verdict.path = ReachPath::Unreachable;
    verdict.reason = ReachReason::ProbeUnanswered;
    return verdict;
  }
  if (signals.dial_back_ok) {
    verdict.path = signals.dial_back_via_mapping ? ReachPath::Mapped : ReachPath::Direct;
    verdict.address = signals.dial_back_dialed;
    return verdict;
  }
  verdict.path = ReachPath::Unreachable;
  const RouterMappingSignals& mapping = signals.mapping;
  if (!mapping.tried) {
    // The host keeps mapping off: only an unproven dial-back is a reason to name (HR008).
    verdict.reason = signals.dial_back_unproven ? ReachReason::ForwardUnverified : ReachReason::None;
    return verdict;
  }
  if (!mapping.external_ip.empty() && IsCarrierNatIpv4(mapping.external_ip)) {
    verdict.reason = ReachReason::CarrierNat;
  } else if (!mapping.external_ip.empty() && IsPrivateIpv4(mapping.external_ip)) {
    verdict.reason = ReachReason::DoubleNat;
  } else if (mapping.protocol != RouterMappingProtocol::None) {
    verdict.reason = ReachReason::DoubleNat; // mapped, and nobody outside reaches it
  } else if (mapping.refused) {
    verdict.reason = ReachReason::MappingRefused;
  } else if (signals.dial_back_unproven) {
    verdict.reason = ReachReason::ForwardUnverified; // no router protocol, yet the seed got in: a forward by hand
  } else {
    verdict.reason = ReachReason::NoRouterProtocol;
  }
  return verdict;
}

ReachVerdict WithRelayedRung(ReachVerdict climbed, const RelayParkSignals& park) {
  if (climbed.path != ReachPath::Unreachable) {
    return climbed;
  }
  if (!park.relays.empty()) {
    climbed.path = ReachPath::Relayed;
    climbed.relays = park.relays;
    if (climbed.relays.size() > kMaxNamedRelays) {
      climbed.relays.resize(kMaxNamedRelays);
    }
    return climbed;
  }
  if (park.tried && climbed.reason != ReachReason::ProbeUnanswered) {
    climbed.reason = ReachReason::NoPublicNode;
  }
  return climbed;
}

const char* ReachPathKey(const ReachPath path) {
  switch (path) {
    case ReachPath::Direct:
      return "direct";
    case ReachPath::Mapped:
      return "mapped";
    case ReachPath::Relayed:
      return "relayed";
    case ReachPath::Unreachable:
      return "unreachable";
    case ReachPath::Unknown:
    default:
      return "unknown";
  }
}

const char* ReachReasonKey(const ReachReason reason) {
  switch (reason) {
    case ReachReason::NoRouterProtocol:
      return "no_router_protocol";
    case ReachReason::MappingRefused:
      return "mapping_refused";
    case ReachReason::DoubleNat:
      return "double_nat";
    case ReachReason::CarrierNat:
      return "carrier_nat";
    case ReachReason::NoPublicNode:
      return "no_public_node";
    case ReachReason::ProbeUnanswered:
      return "probe_unanswered";
    case ReachReason::ForwardUnverified:
      return "forward_unverified";
    case ReachReason::NoInboundSeen:
      return "no_inbound_seen";
    case ReachReason::None:
    default:
      return "";
  }
}

const char* RouterMappingProtocolKey(const RouterMappingProtocol protocol) {
  switch (protocol) {
    case RouterMappingProtocol::Pcp:
      return "pcp";
    case RouterMappingProtocol::NatPmp:
      return "nat_pmp";
    case RouterMappingProtocol::Upnp:
      return "upnp";
    case RouterMappingProtocol::None:
    default:
      return "";
  }
}

bool IsCarrierNatIpv4(const std::string& dotted_quad) {
  std::array<int, 4> octets{};
  return ParseIpv4Octets(dotted_quad, octets) && octets[0] == 100 && octets[1] >= 64 && octets[1] <= 127;
}

bool IsPrivateIpv4(const std::string& dotted_quad) {
  if (dotted_quad == "0.0.0.0" || dotted_quad == "127.0.0.1") {
    return true;
  }
  std::array<int, 4> octets{};
  if (!ParseIpv4Octets(dotted_quad, octets)) {
    return true;
  }
  if (octets[0] == 10) {
    return true;
  }
  if (octets[0] == 172 && octets[1] >= 16 && octets[1] <= 31) {
    return true;
  }
  if (octets[0] == 192 && octets[1] == 168) {
    return true;
  }
  if (octets[0] == 169 && octets[1] == 254) {
    return true;
  }
  return false;
}

bool IsPublicIpv4(const std::string& dotted_quad) {
  if (dotted_quad.empty()) {
    return false;
  }
  return !IsPrivateIpv4(dotted_quad);
}

bool IsLikelyUndialableLanIpv4(const std::string& dotted_quad) {
  // libvirt virbr0 default NAT network — UP/NO-CARRIER on many Linux desktops; phones cannot
  // route to it. Dogfood: Samsung mDNS kept overwriting a call's relay attach address /ip4/192.168.1.x with this.
  std::array<int, 4> octets{};
  if (!ParseIpv4Octets(dotted_quad, octets)) {
    return false;
  }
  if (octets[0] == 169 && octets[1] == 254) {
    // Link-local / APIPA (also VPN tun interfaces such as utun*): never a dialable peer address.
    return true;
  }
  return octets[0] == 192 && octets[1] == 168 && octets[2] == 122;
}

bool IsVirtualLanIfaceName(const std::string& ifname) {
  if (ifname.empty()) {
    return false;
  }
  auto starts_with = [&](const char* prefix) {
    const size_t n = std::char_traits<char>::length(prefix);
    return ifname.size() >= n && ifname.compare(0, n, prefix) == 0;
  };
  return starts_with("virbr") || starts_with("docker") || starts_with("veth") || starts_with("lxcbr") ||
         starts_with("br-") || starts_with("vmnet") || starts_with("vboxnet") || starts_with("zt") ||
         starts_with("tailscale") || ifname == "docker0";
}

bool IsGlobalIpv6(const std::string& addr) {
  if (addr.empty() || addr.find(':') == std::string::npos) {
    return false;
  }
  if (addr.rfind("fe80:", 0) == 0 || addr.rfind("FE80:", 0) == 0) {
    return false;
  }
  if (addr.rfind("fc", 0) == 0 || addr.rfind("fd", 0) == 0 || addr.rfind("FC", 0) == 0 || addr.rfind("FD", 0) == 0) {
    return false;
  }
  if (addr == "::1") {
    return false;
  }
  return true;
}

std::string IpHostFromMultiaddrPrefix(const std::string& multiaddr) {
  if (multiaddr.rfind("/ip4/", 0) == 0) {
    const size_t start = 5;
    const size_t end = multiaddr.find('/', start);
    return multiaddr.substr(start, end == std::string::npos ? std::string::npos : end - start);
  }
  if (multiaddr.rfind("/ip6/", 0) == 0) {
    const size_t start = 5;
    const size_t end = multiaddr.find('/', start);
    std::string host = multiaddr.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (!host.empty() && host.front() == '[' && host.back() == ']') {
      host = host.substr(1, host.size() - 2);
    }
    return host;
  }
  return {};
}

bool ShouldSkipUpnpForListen(const std::string& bound_listen_multiaddr) {
  const auto tcp_pos = bound_listen_multiaddr.find("/tcp/");
  const auto udp_pos = bound_listen_multiaddr.find("/udp/");
  size_t cut = std::string::npos;
  if (tcp_pos != std::string::npos) {
    cut = tcp_pos;
  }
  if (udp_pos != std::string::npos && (cut == std::string::npos || udp_pos < cut)) {
    cut = udp_pos;
  }
  const std::string prefix = cut == std::string::npos ? bound_listen_multiaddr : bound_listen_multiaddr.substr(0, cut);
  const std::string ip = IpHostFromMultiaddrPrefix(prefix);
  if (ip.empty() || ip == "0.0.0.0" || ip == "::") {
    return false;
  }
  if (prefix.rfind("/ip6/", 0) == 0 || bound_listen_multiaddr.rfind("/ip6/", 0) == 0) {
    return IsGlobalIpv6(ip);
  }
  return IsPublicIpv4(ip);
}

std::vector<std::string> ConfiguredPublicAddresses(const std::vector<std::string>& advertised_multiaddrs,
                                                   const std::string& local_peer_id) {
  std::vector<std::string> out;
  for (const std::string& ma : advertised_multiaddrs) {
    // Configured entries may omit /p2p/ (EnsurePeerIdSuffix adds it), so no full ParseAdpMultiaddr here.
    if (ma.find("/adp/") == std::string::npos || !UdpPortFromMultiaddr(ma)) {
      continue;
    }
    const std::string host = IpHostFromMultiaddrPrefix(ma);
    std::array<int, 4> octets{};
    const bool public_v4 = ma.rfind("/ip4/", 0) == 0 && ParseIpv4Octets(host, octets) && octets[0] != 0 &&
                           octets[0] != 127 && IsPublicIpv4(host);
    const bool global_v6 = ma.rfind("/ip6/", 0) == 0 && host != "::" && IsGlobalIpv6(host);
    if (public_v4 || global_v6) {
      AppendUnique(out, EnsurePeerIdSuffix(ma, local_peer_id));
    }
  }
  return out;
}

int64_t ReachWallMsNow() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

const char* ReachBasisKey(const ReachBasis basis) {
  switch (basis) {
    case ReachBasis::Probed:
      return "probed";
    case ReachBasis::Configured:
      return "configured";
    case ReachBasis::Seen:
      return "seen";
    case ReachBasis::None:
    default:
      return "none";
  }
}

std::vector<std::string> BuildAmpReachabilityProbeTargets(const std::string& amp_listen_multiaddr,
                                                          const std::string& local_peer_id,
                                                          const std::string& upnp_external_ip,
                                                          const std::vector<std::string>& advertised_multiaddrs) {
  // The seed only dials a target on the requester's observed host, so the advertised public address is
  // what makes NAT/EIP hosts (private NIC, wildcard listen) probeable.
  std::vector<std::string> targets = ConfiguredPublicAddresses(advertised_multiaddrs, local_peer_id);
  const auto port = UdpPortFromMultiaddr(amp_listen_multiaddr);
  if (!port || *port <= 0) {
    AppendUnique(targets, EnsurePeerIdSuffix(amp_listen_multiaddr, local_peer_id));
    return RankAmpDialMultiaddrs(std::move(targets));
  }

  auto append_adp_ip4 = [&](const std::string& ip) {
    if (ip.empty() || ip == "0.0.0.0" || ip == "127.0.0.1") {
      return;
    }
    AppendUnique(targets, EnsurePeerIdSuffix("/ip4/" + ip + pp::amp::AdpUdpSegment(static_cast<uint16_t>(*port)),
                                             local_peer_id));
  };

  auto append_adp_ip6 = [&](const std::string& ip) {
    if (ip.empty() || ip == "::" || ip == "::1" || !IsGlobalIpv6(ip)) {
      return;
    }
    AppendUnique(targets, EnsurePeerIdSuffix("/ip6/" + ip + pp::amp::AdpUdpSegment(static_cast<uint16_t>(*port)),
                                             local_peer_id));
  };

  const auto netif = reachability_netif::NetIfSnapshot::Current(); // held: the loops read into it
  for (const std::string& ip : netif->global_ipv6) {
    append_adp_ip6(ip);
  }
  if (!upnp_external_ip.empty() && IsPublicIpv4(upnp_external_ip)) {
    append_adp_ip4(upnp_external_ip);
  }
  for (const std::string& ip : netif->public_ipv4) {
    if (IsPublicIpv4(ip)) {
      append_adp_ip4(ip);
    }
  }
  AppendUnique(targets, EnsurePeerIdSuffix(amp_listen_multiaddr, local_peer_id));
  return RankAmpDialMultiaddrs(std::move(targets));
}

bool DialBackProvesReach(const ReachabilitySignals& signals, const bool host_has_public_ipv4,
                         const std::vector<std::string>& configured) {
  if (!signals.dial_back_ok) {
    return false;
  }
  const std::string host = IpHostFromMultiaddrPrefix(signals.dial_back_dialed);
  const auto port = UdpPortFromMultiaddr(signals.dial_back_dialed);
  for (const std::string& ma : configured) {
    if (IpHostFromMultiaddrPrefix(ma) == host && UdpPortFromMultiaddr(ma) == port) {
      return true; // the operator's word
    }
  }
  if (host_has_public_ipv4) {
    return true;
  }
  const bool seed_flow = !signals.dial_back_observed.empty() &&
                         IpHostFromMultiaddrPrefix(signals.dial_back_observed) == host &&
                         UdpPortFromMultiaddr(signals.dial_back_observed) == port;
  return !seed_flow;
}

std::vector<std::string> BuildMappedProbeTargets(const RouterMappingSignals& mapping,
                                                 const std::string& local_peer_id) {
  std::vector<std::string> targets;
  if (!mapping.pinhole_ip.empty() && IsGlobalIpv6(mapping.pinhole_ip) && mapping.pinhole_port > 0 &&
      mapping.pinhole_port <= 65535) {
    AppendUnique(targets, EnsurePeerIdSuffix("/ip6/" + mapping.pinhole_ip +
                                                 pp::amp::AdpUdpSegment(static_cast<uint16_t>(mapping.pinhole_port)),
                                             local_peer_id));
  }
  if (mapping.protocol != RouterMappingProtocol::None && IsPublicIpv4(mapping.external_ip) &&
      !IsCarrierNatIpv4(mapping.external_ip) && mapping.external_port > 0 && mapping.external_port <= 65535) {
    AppendUnique(targets, EnsurePeerIdSuffix("/ip4/" + mapping.external_ip +
                                                 pp::amp::AdpUdpSegment(static_cast<uint16_t>(mapping.external_port)),
                                             local_peer_id));
  }
  return targets;
}

std::string BuildObservedHostProbeTarget(const std::string& observed_multiaddr, const std::string& amp_listen_multiaddr,
                                         const std::string& local_peer_id) {
  const auto port = UdpPortFromMultiaddr(amp_listen_multiaddr);
  if (!port || *port <= 0 || *port > 65535) {
    return {};
  }
  const std::string host = IpHostFromMultiaddrPrefix(observed_multiaddr);
  std::array<int, 4> octets{};
  const bool public_v4 = observed_multiaddr.rfind("/ip4/", 0) == 0 && ParseIpv4Octets(host, octets) && octets[0] != 0 &&
                         octets[0] != 127 && IsPublicIpv4(host);
  const bool global_v6 = observed_multiaddr.rfind("/ip6/", 0) == 0 && host != "::" && IsGlobalIpv6(host);
  if (!public_v4 && !global_v6) {
    return {};
  }
  const std::string family = public_v4 ? "/ip4/" : "/ip6/";
  return EnsurePeerIdSuffix(family + host + pp::amp::AdpUdpSegment(static_cast<uint16_t>(*port)), local_peer_id);
}

std::vector<std::string> EnumerateDialableLanIpv4Hosts() {
  std::vector<std::string> out;
  const auto netif = reachability_netif::NetIfSnapshot::Current(); // held: the loop reads into it
  for (const auto& iface : netif->lan_ipv4) {
    if (!iface.up_running_non_loopback) {
      continue;
    }
    if (!iface.ifname.empty() && IsVirtualLanIfaceName(iface.ifname)) {
      continue;
    }
    const std::string& ip = iface.ip;
    if (ip == "127.0.0.1" || !IsPrivateIpv4(ip) || IsLikelyUndialableLanIpv4(ip)) {
      continue;
    }
    AppendUnique(out, ip);
  }
  return out;
}

std::vector<std::string> BuildAmpLanAdvertisedAddrs(const std::string& amp_listen_multiaddr,
                                                    const std::string& local_peer_id) {
  std::vector<std::string> out;
  if (amp_listen_multiaddr.empty() || local_peer_id.empty()) {
    return out;
  }
  auto parsed = pp::amp::ParseAdpMultiaddr(amp_listen_multiaddr);
  if (!parsed) {
    return out;
  }
  const uint16_t port = parsed->endpoint.port;
  if (port == 0) {
    return out;
  }
  const std::string peer = !parsed->peer_id.empty() ? parsed->peer_id : local_peer_id;
  for (const std::string& ip : EnumerateDialableLanIpv4Hosts()) {
    std::array<int, 4> octets{};
    if (!ParseIpv4Octets(ip, octets)) {
      continue;
    }
    auto ep = pp::adp::IpEndpoint::V4(static_cast<uint8_t>(octets[0]), static_cast<uint8_t>(octets[1]),
                                      static_cast<uint8_t>(octets[2]), static_cast<uint8_t>(octets[3]), port);
    if (auto formatted = pp::amp::FormatAdpMultiaddr(ep, peer)) {
      AppendUnique(out, *formatted);
    }
  }
  if (out.empty()) {
    // No LAN expansion — keep concrete non-wildcard listen if already dialable.
    const std::string host = IpHostFromMultiaddrPrefix(amp_listen_multiaddr);
    if (!host.empty() && host != "0.0.0.0" && host != "::") {
      AppendUnique(out, EnsurePeerIdSuffix(amp_listen_multiaddr, peer));
    }
  }
  return out;
}

std::vector<std::string> BuildAmpGlobalIpv6AdvertisedAddrs(const std::string& amp_listen_multiaddr,
                                                           const std::string& local_peer_id,
                                                           const std::vector<std::string>& hosts) {
  std::vector<std::string> out;
  if (amp_listen_multiaddr.empty() || local_peer_id.empty()) {
    return out;
  }
  const auto port = UdpPortFromMultiaddr(amp_listen_multiaddr);
  if (!port || *port <= 0) {
    return out;
  }
  const std::vector<std::string> ipv6_hosts =
      hosts.empty() ? reachability_netif::NetIfSnapshot::Current()->global_ipv6 : hosts;
  for (const std::string& ip : ipv6_hosts) {
    if (!IsGlobalIpv6(ip)) {
      continue;
    }
    const std::string ma =
        EnsurePeerIdSuffix("/ip6/" + ip + pp::amp::AdpUdpSegment(static_cast<uint16_t>(*port)), local_peer_id);
    // Prefer FormatAdpMultiaddr round-trip when parseable so ingest matches dial.
    if (auto parsed = pp::amp::ParseAdpMultiaddr(ma)) {
      if (auto formatted = pp::amp::FormatAdpMultiaddr(parsed->endpoint, parsed->peer_id)) {
        AppendUnique(out, *formatted);
        continue;
      }
    }
    AppendUnique(out, ma);
  }
  return out;
}

int AmpDialMultiaddrRank(const std::string& multiaddr) {
  if (multiaddr.empty()) {
    return 100;
  }
  const std::string host = IpHostFromMultiaddrPrefix(multiaddr);
  if (host.empty() || host == "0.0.0.0" || host == "::" || host == "127.0.0.1" || host == "::1") {
    return 90;
  }
  if (multiaddr.rfind("/ip6/", 0) == 0) {
    return IsGlobalIpv6(host) ? 0 : 80;
  }
  if (multiaddr.rfind("/ip4/", 0) == 0) {
    if (IsPublicIpv4(host)) {
      return 10;
    }
    if (IsPrivateIpv4(host)) {
      return 20;
    }
  }
  return 50;
}

std::vector<std::string> RankAmpDialMultiaddrs(std::vector<std::string> multiaddrs) {
  // No dialer's context: the order we advertise in (global /ip6 first), for a peer whose interfaces we do not
  // know. A dial from here passes CollectAmpDialLocalContext() instead.
  AmpDialLocalContext unknown_dialer;
  unknown_dialer.has_global_ipv6 = true;
  return RankAmpDialMultiaddrs(std::move(multiaddrs), unknown_dialer);
}

AmpDialLocalContext CollectAmpDialLocalContext() {
  AmpDialLocalContext ctx;
  ctx.lan_ipv4_hosts = EnumerateDialableLanIpv4Hosts();
  ctx.has_global_ipv6 = !reachability_netif::NetIfSnapshot::Current()->global_ipv6.empty();
  return ctx;
}

namespace {

bool SameIpv4Slash24(const std::string& a, const std::string& b) {
  std::array<int, 4> oa{};
  std::array<int, 4> ob{};
  return ParseIpv4Octets(a, oa) && ParseIpv4Octets(b, ob) && oa[0] == ob[0] && oa[1] == ob[1] && oa[2] == ob[2];
}

int AmpDialMultiaddrRankWithContext(const std::string& multiaddr, const AmpDialLocalContext& ctx) {
  // Equal-rank global addrs need candidate probing (happy eyeballs), not an env prefix pin.
  if (OnOurLan(multiaddr, ctx)) {
    return -10; // peer on our own subnet: best possible path, no NAT involved
  }
  if (multiaddr.rfind("/ip6/", 0) == 0 && !ctx.has_global_ipv6) {
    return 70; // we cannot send to it from a v4 socket; keep it only as a last resort
  }
  return AmpDialMultiaddrRank(multiaddr);
}

} // namespace

bool OnOurLan(const std::string& multiaddr, const AmpDialLocalContext& ctx) {
  const std::string host = IpHostFromMultiaddrPrefix(multiaddr);
  return multiaddr.rfind("/ip4/", 0) == 0 && IsPrivateIpv4(host) &&
         std::any_of(ctx.lan_ipv4_hosts.begin(), ctx.lan_ipv4_hosts.end(),
                     [&host](const std::string& local) { return SameIpv4Slash24(host, local); });
}

std::vector<std::string> RankAmpDialMultiaddrs(std::vector<std::string> multiaddrs, const AmpDialLocalContext& ctx) {
  std::stable_sort(multiaddrs.begin(), multiaddrs.end(), [&ctx](const std::string& a, const std::string& b) {
    const int ra = AmpDialMultiaddrRankWithContext(a, ctx);
    const int rb = AmpDialMultiaddrRankWithContext(b, ctx);
    if (ra != rb) {
      return ra < rb;
    }
    return a < b;
  });
  return multiaddrs;
}

} // namespace pp::mesh
