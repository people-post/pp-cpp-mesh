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

std::string NetworkOfAddress(const std::string_view multiaddr) {
  auto parsed = pp::amp::ParseAdpMultiaddr(multiaddr);
  if (!parsed) {
    return {};
  }
  return parsed->IsHostname() ? std::string(kHostnameNetwork) : NetworkOfEndpoint(parsed->endpoint);
}

} // namespace pp::mesh
