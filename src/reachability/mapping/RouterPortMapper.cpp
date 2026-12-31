#include "mesh/reachability/RouterPortMapper.h"

#include "mesh/reachability/NatTraversal.h"

#include <algorithm>
#include <random>
#include <string>

namespace pp::mesh {

namespace {

constexpr auto kReleaseWait = std::chrono::milliseconds(500);

pcp::Nonce FreshNonce() {
  std::random_device random;
  pcp::Nonce nonce{};
  for (auto& byte : nonce) {
    byte = static_cast<uint8_t>(random() & 0xff);
  }
  return nonce;
}

uint32_t Shorter(uint32_t a, uint32_t b) {
  if (a == 0) {
    return b;
  }
  if (b == 0) {
    return a;
  }
  return std::min(a, b);
}

pcp::Address AddressOr(const std::string& ip, const char* fallback) {
  if (auto address = pcp::AddressFromString(ip)) {
    return *address;
  }
  return *pcp::AddressFromString(fallback);
}

void Note(RouterMappingSignals& out, const std::string& what) {
  out.error += out.error.empty() ? what : "; " + what;
}

} // namespace

RouterPortMapper::RouterPortMapper(RouterMapperDeps deps) : deps_(std::move(deps)) {}

uint16_t RouterPortMapper::Suggested(const RouterMapRequest& request, const Held& held,
                                     const RouterMappingProtocol protocol) {
  if (held.protocol == protocol && held.external_port != 0 && held.external_port != request.avoid_external_port) {
    return held.external_port;
  }
  if (request.internal_port != request.avoid_external_port) {
    return request.internal_port;
  }
  return static_cast<uint16_t>(request.internal_port == 65535 ? 1024 : request.internal_port + 1);
}

bool RouterPortMapper::Holds() const {
  return v4_.protocol != RouterMappingProtocol::None || v6_.protocol != RouterMappingProtocol::None;
}

std::optional<pcp::MapResponse> RouterPortMapper::PcpMap(router_net::RouterSocket& socket,
                                                         const pcp::MapRequest& request,
                                                         const std::chrono::milliseconds wait, bool& natpmp_answer) {
  natpmp_answer = false;
  const auto answer = socket.Exchange(pcp::EncodeMap(request), wait, [&request](const std::vector<uint8_t>& bytes) {
    if (pcp::IsNatPmpVersionAnswer(bytes)) {
      return true;
    }
    const auto response = pcp::DecodeMapResponse(bytes);
    return response && response->nonce == request.nonce;
  });
  if (!answer) {
    return std::nullopt;
  }
  if (pcp::IsNatPmpVersionAnswer(*answer)) {
    natpmp_answer = true;
    return std::nullopt;
  }
  return pcp::DecodeMapResponse(*answer);
}

RouterMappingSignals RouterPortMapper::Map(const RouterMapRequest& request) {
  RouterMappingSignals out;
  out.tried = true;
  if (request.internal_port == 0) {
    out.error = "no port to map";
    return out;
  }
  // The socket moved to another port: what is held for the old one is deleted, and the new one mapped afresh.
  if (v4_.protocol != RouterMappingProtocol::None && v4_.internal_port != request.internal_port) {
    ReleaseHeld(v4_, false);
  }
  if (v6_.protocol != RouterMappingProtocol::None && v6_.internal_port != request.internal_port) {
    ReleaseHeld(v6_, true);
  }
  const router_net::Gateways gateways = deps_.discover ? deps_.discover() : router_net::Gateways{};
  MapIpv4(gateways, request, out);
  if (!request.global_ipv6.empty()) {
    MapIpv6(gateways, request, out);
  } else {
    v6_ = {}; // no global address any more: its pinhole went with it
  }
  return out;
}

void RouterPortMapper::MapIpv4(const router_net::Gateways& gateways, const RouterMapRequest& request,
                               RouterMappingSignals& out) {
  if (gateways.ipv4.empty()) {
    v4_ = {};
    Note(out, "no IPv4 default gateway");
    return;
  }
  if (v4_.protocol != RouterMappingProtocol::None && v4_.router != gateways.ipv4) {
    v4_ = {}; // another router: the old one's mapping is gone with it
  }
  const Held held = v4_;
  v4_ = {};

  if (held.protocol != RouterMappingProtocol::Upnp) {
    router_net::RouterSocket socket;
    if (socket.Open(gateways.ipv4, 0, deps_.server_port)) {
      bool natpmp = held.protocol == RouterMappingProtocol::NatPmp;
      if (!natpmp) {
        const bool renew = held.protocol == RouterMappingProtocol::Pcp;
        pcp::MapRequest map;
        map.nonce = renew ? held.nonce : FreshNonce();
        map.client = AddressOr(socket.LocalIp(), "0.0.0.0");
        map.internal_port = request.internal_port;
        map.suggested_external_port = Suggested(request, held, RouterMappingProtocol::Pcp);
        map.suggested_external = AddressOr(renew ? held.external_ip : std::string(), "0.0.0.0");
        map.lifetime_s = request.lifetime_s;
        if (const auto response = PcpMap(socket, map, request.wait, natpmp)) {
          if (response->result == static_cast<uint8_t>(pcp::Result::Success)) {
            v4_ = {RouterMappingProtocol::Pcp,
                   gateways.ipv4,
                   0,
                   map.nonce,
                   socket.LocalIp(),
                   request.internal_port,
                   response->external_port,
                   pcp::AddressToString(response->external),
                   {}};
            out.protocol = RouterMappingProtocol::Pcp;
            out.external_ip = v4_.external_ip;
            out.external_port = v4_.external_port;
            out.lifetime_s = Shorter(out.lifetime_s, response->lifetime_s);
            return;
          }
          out.refused = true;
          Note(out, "PCP refused (result " + std::to_string(response->result) + ")");
        } else if (!natpmp) {
          Note(out, "no PCP or NAT-PMP answer");
        }
      }
      if (natpmp) {
        if (const auto answer = socket.Exchange(pcp::natpmp::EncodeExternalAddress(), request.wait,
                                                [](const std::vector<uint8_t>& bytes) {
                                                  return pcp::natpmp::DecodeExternalAddress(bytes).has_value();
                                                })) {
          const auto external = pcp::natpmp::DecodeExternalAddress(*answer);
          if (external->result == 0) {
            out.external_ip = external->ip;
          }
        }
        const uint16_t suggested = Suggested(request, held, RouterMappingProtocol::NatPmp);
        const uint16_t internal = request.internal_port;
        if (const auto answer = socket.Exchange(pcp::natpmp::EncodeMapUdp(internal, suggested, request.lifetime_s),
                                                request.wait, [internal](const std::vector<uint8_t>& bytes) {
                                                  const auto mapped = pcp::natpmp::DecodeMapUdp(bytes);
                                                  return mapped && mapped->internal_port == internal;
                                                })) {
          const auto mapped = pcp::natpmp::DecodeMapUdp(*answer);
          if (mapped->result == 0) {
            v4_ = {RouterMappingProtocol::NatPmp, gateways.ipv4,   0, {}, socket.LocalIp(), internal,
                   mapped->external_port,         out.external_ip, {}};
            out.protocol = RouterMappingProtocol::NatPmp;
            out.external_port = mapped->external_port;
            out.lifetime_s = Shorter(out.lifetime_s, mapped->lifetime_s);
            return;
          }
          out.refused = true;
          Note(out, "NAT-PMP refused (result " + std::to_string(mapped->result) + ")");
        } else {
          Note(out, "no NAT-PMP mapping answer");
        }
      }
    } else {
      Note(out, "no socket toward the router");
    }
  }

  if (!deps_.upnp) {
    return;
  }
  const int suggested = Suggested(request, held, RouterMappingProtocol::Upnp);
  const UpnpMappingResult upnp = TryUpnpUdpPortMapping(request.internal_port, suggested, request.lifetime_s);
  if (upnp.ok) {
    v4_ = {RouterMappingProtocol::Upnp,
           gateways.ipv4,
           0,
           {},
           {},
           request.internal_port,
           static_cast<uint16_t>(upnp.external_port),
           upnp.external_ip,
           {}};
    out.protocol = RouterMappingProtocol::Upnp;
    out.external_ip = upnp.external_ip;
    out.external_port = upnp.external_port;
    out.lifetime_s = Shorter(out.lifetime_s, request.lifetime_s);
    return;
  }
  if (upnp.igd_found) {
    out.refused = true;
    if (out.external_ip.empty()) {
      out.external_ip = upnp.external_ip;
    }
  }
  Note(out, upnp.error);
}

void RouterPortMapper::MapIpv6(const router_net::Gateways& gateways, const RouterMapRequest& request,
                               RouterMappingSignals& out) {
  if (v6_.protocol != RouterMappingProtocol::None &&
      (v6_.router != gateways.ipv6 || v6_.client_ip != request.global_ipv6)) {
    v6_ = {}; // another router or another address: the old pinhole is not ours to keep
  }
  const Held held = v6_;
  v6_ = {};
  const auto record = [&](RouterMappingProtocol protocol, const std::string& ip, uint16_t port, uint32_t lifetime) {
    out.pinhole_ip = ip;
    out.pinhole_port = port;
    out.lifetime_s = Shorter(out.lifetime_s, lifetime);
    if (out.protocol == RouterMappingProtocol::None) {
      out.protocol = protocol;
    }
  };

  if (!gateways.ipv6.empty() && held.protocol != RouterMappingProtocol::Upnp) {
    router_net::RouterSocket socket;
    if (socket.Open(gateways.ipv6, gateways.ipv6_scope, deps_.server_port, request.global_ipv6)) {
      const bool renew = held.protocol == RouterMappingProtocol::Pcp;
      pcp::MapRequest map;
      map.nonce = renew ? held.nonce : FreshNonce();
      map.client = AddressOr(request.global_ipv6, "::");
      map.internal_port = request.internal_port;
      map.suggested_external_port = request.internal_port;
      map.suggested_external = map.client;
      map.lifetime_s = request.lifetime_s;
      bool natpmp = false; // NAT-PMP has no IPv6
      if (const auto response = PcpMap(socket, map, request.wait, natpmp)) {
        if (response->result == static_cast<uint8_t>(pcp::Result::Success)) {
          v6_ = {RouterMappingProtocol::Pcp,
                 gateways.ipv6,
                 gateways.ipv6_scope,
                 map.nonce,
                 request.global_ipv6,
                 request.internal_port,
                 response->external_port,
                 pcp::AddressToString(response->external),
                 {}};
          record(RouterMappingProtocol::Pcp, v6_.external_ip, v6_.external_port, response->lifetime_s);
          return;
        }
        out.refused = true;
        Note(out, "PCP pinhole refused (result " + std::to_string(response->result) + ")");
      }
    }
  }

  if (!deps_.upnp) {
    return;
  }
  const UpnpPinholeResult upnp =
      TryUpnpUdpPinhole(request.global_ipv6, request.internal_port, request.lifetime_s, held.unique_id);
  if (upnp.ok) {
    v6_ = {RouterMappingProtocol::Upnp,
           gateways.ipv6,
           gateways.ipv6_scope,
           {},
           request.global_ipv6,
           request.internal_port,
           request.internal_port,
           request.global_ipv6,
           upnp.unique_id};
    record(RouterMappingProtocol::Upnp, request.global_ipv6, request.internal_port, request.lifetime_s);
    return;
  }
  Note(out, upnp.error);
}

void RouterPortMapper::ReleaseHeld(Held& held, const bool ipv6) {
  switch (held.protocol) {
    case RouterMappingProtocol::Pcp: {
      router_net::RouterSocket socket;
      if (socket.Open(held.router, held.scope, deps_.server_port, ipv6 ? held.client_ip : std::string())) {
        pcp::MapRequest map;
        map.nonce = held.nonce;
        map.client = AddressOr(ipv6 ? held.client_ip : socket.LocalIp(), ipv6 ? "::" : "0.0.0.0");
        map.internal_port = held.internal_port;
        map.suggested_external = AddressOr({}, ipv6 ? "::" : "0.0.0.0");
        map.lifetime_s = 0;
        bool natpmp = false;
        (void)PcpMap(socket, map, kReleaseWait, natpmp);
      }
      break;
    }
    case RouterMappingProtocol::NatPmp: {
      router_net::RouterSocket socket;
      if (socket.Open(held.router, 0, deps_.server_port)) {
        const uint16_t internal = held.internal_port;
        (void)socket.Exchange(pcp::natpmp::EncodeMapUdp(internal, 0, 0), kReleaseWait,
                              [internal](const std::vector<uint8_t>& bytes) {
                                const auto mapped = pcp::natpmp::DecodeMapUdp(bytes);
                                return mapped && mapped->internal_port == internal;
                              });
      }
      break;
    }
    case RouterMappingProtocol::Upnp:
      if (ipv6) {
        ReleaseUpnpUdpPinhole(held.unique_id);
      } else {
        ReleaseUpnpUdpPortMapping(held.external_port);
      }
      break;
    case RouterMappingProtocol::None:
      break;
  }
  held = {};
}

void RouterPortMapper::Release() {
  ReleaseHeld(v4_, false);
  ReleaseHeld(v6_, true);
}

} // namespace pp::mesh
