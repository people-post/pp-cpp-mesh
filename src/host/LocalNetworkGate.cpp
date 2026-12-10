#include "mesh/host/LocalNetworkGate.h"

#include <utility>

namespace pp::mesh {

namespace {

bool IsLocalIpv4(const uint8_t a, const uint8_t b, const uint8_t c, const uint8_t d) {
  return a == 10                           // 10/8
         || (a == 172 && (b & 0xF0) == 16) // 172.16/12
         || (a == 192 && b == 168)         // 192.168/16
         || (a == 169 && b == 254)         // link-local
         || (a & 0xF0) == 224              // multicast
         || (a == 255 && b == 255 && c == 255 && d == 255);
}

} // namespace

bool IsLocalNetworkDestination(const pp::adp::IpEndpoint& peer) {
  const auto& x = peer.addr;
  if (peer.family == pp::adp::IpEndpoint::Family::V4) {
    return IsLocalIpv4(x[0], x[1], x[2], x[3]);
  }
  bool mapped = x[10] == 0xFF && x[11] == 0xFF; // ::ffff:a.b.c.d
  for (int i = 0; i < 10 && mapped; ++i) {
    mapped = x[i] == 0;
  }
  if (mapped) {
    return IsLocalIpv4(x[12], x[13], x[14], x[15]);
  }
  return (x[0] == 0xFE && (x[1] & 0xC0) == 0x80) // fe80::/10, link-local
         || (x[0] & 0xFE) == 0xFC                // fc00::/7, unique local
         || x[0] == 0xFF;                        // ff00::/8, multicast
}

LocalNetworkGateIo::LocalNetworkGateIo(std::shared_ptr<pp::adp::DatagramIo> inner) : inner_(std::move(inner)) {}

void LocalNetworkGateIo::SetAllowed(const bool allowed) {
  if (allowed_.exchange(allowed, std::memory_order_acq_rel) != allowed && !allowed) {
    std::lock_guard lock(reported_mu_);
    reported_.clear(); // each destination is reported again the next time it is refused
  }
}

std::optional<Error> LocalNetworkGateIo::Gate(const pp::adp::IpEndpoint& peer) {
  if (allowed_.load(std::memory_order_acquire) || !IsLocalNetworkDestination(peer)) {
    return std::nullopt;
  }
  refused_.fetch_add(1, std::memory_order_relaxed);
  bool first = false;
  {
    std::lock_guard lock(reported_mu_);
    first = reported_.insert(peer).second;
  }
  if (on_refused_) {
    on_refused_(peer, first);
  }
  return Error(pp::adp::kDatagramSendUnreachable, "local network not allowed");
}

Roe<void> LocalNetworkGateIo::SendTo(const pp::adp::IpEndpoint& peer, const std::span<const uint8_t> datagram) {
  if (auto refused = Gate(peer)) {
    return *refused;
  }
  return inner_->SendTo(peer, datagram);
}

Roe<void> LocalNetworkGateIo::SendWithTtl(const pp::adp::IpEndpoint& peer, const std::span<const uint8_t> datagram,
                                          const int ttl) {
  if (auto refused = Gate(peer)) {
    return *refused;
  }
  return inner_->SendWithTtl(peer, datagram, ttl);
}

Roe<void> LocalNetworkGateIo::SendSegments(const pp::adp::IpEndpoint& peer,
                                           const std::span<const std::span<const uint8_t>> parts,
                                           const size_t segment) {
  if (auto refused = Gate(peer)) {
    return *refused;
  }
  return inner_->SendSegments(peer, parts, segment);
}

} // namespace pp::mesh
