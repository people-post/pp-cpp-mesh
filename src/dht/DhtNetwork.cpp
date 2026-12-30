#include "mesh/dht/DhtNetwork.h"

#include "amp/link/AdpMultiaddr.h"

#include <algorithm>
#include <cstdio>

namespace pp::mesh {

std::string NetworkOfEndpoint(const pp::adp::IpEndpoint& endpoint) {
  const auto& a = endpoint.addr;
  char out[40];
  if (endpoint.family == pp::adp::IpEndpoint::Family::V4) {
    std::snprintf(out, sizeof(out), "ip4:%u.%u.%u", a[0], a[1], a[2]);
    return out;
  }
  const bool mapped =
      std::all_of(a.begin(), a.begin() + 10, [](uint8_t b) { return b == 0; }) && a[10] == 0xff && a[11] == 0xff;
  if (mapped) {
    std::snprintf(out, sizeof(out), "ip4:%u.%u.%u", a[12], a[13], a[14]);
    return out;
  }
  std::snprintf(out, sizeof(out), "ip6:%x:%x:%x", (a[0] << 8) | a[1], (a[2] << 8) | a[3], (a[4] << 8) | a[5]);
  return out;
}

std::string NetworkOfLink(const pp::amp::LinkSnapshotEx& link) {
  const std::optional<pp::adp::IpEndpoint>& endpoint =
      link.path_kind == pp::amp::LinkPathKind::Carrier ? link.carrier_remote : link.remote;
  return endpoint ? NetworkOfEndpoint(*endpoint) : std::string();
}

std::string AddressOnLink(const std::string& peer_id, const pp::amp::LinkSnapshotEx& link,
                          const std::vector<std::string>* record_multiaddrs) {
  if (peer_id.empty() || link.peer_id != peer_id || link.path_kind == pp::amp::LinkPathKind::Carrier || !link.remote ||
      (record_multiaddrs && record_multiaddrs->empty())) {
    return {};
  }
  const auto on_its_ip = [&](const std::string& multiaddr, const bool port_too) {
    const auto at = pp::amp::ParseAdpMultiaddr(multiaddr);
    return at && !at->IsHostname() && at->peer_id == peer_id && at->endpoint.family == link.remote->family &&
           at->endpoint.addr == link.remote->addr && (!port_too || at->endpoint.port == link.remote->port);
  };
  if (on_its_ip(link.base.multiaddr, /*port_too=*/true)) {
    return link.base.multiaddr; // where the link is: the peer was reached right there
  }
  for (const std::string& multiaddr : record_multiaddrs ? *record_multiaddrs : std::vector<std::string>{}) {
    if (on_its_ip(multiaddr, /*port_too=*/false)) {
      return multiaddr;
    }
  }
  return on_its_ip(link.base.multiaddr, /*port_too=*/false) ? link.base.multiaddr : std::string();
}

std::string NetworkOfAddress(const std::string_view multiaddr) {
  auto parsed = pp::amp::ParseAdpMultiaddr(multiaddr);
  if (!parsed) {
    return {};
  }
  return parsed->IsHostname() ? std::string(kHostnameNetwork) : NetworkOfEndpoint(parsed->endpoint);
}

} // namespace pp::mesh
