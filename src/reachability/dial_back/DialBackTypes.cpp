#include "mesh/reachability/dial_back/DialBackTypes.h"

#include "common/net/PublicAddress.h"

#include <cstring>

namespace pp::mesh {

DialBackFailure WrapDialBackLinkFailure(const pp::amp::LinkFailure& child) {
  using Err = DialBackErr;
  using Failure = DialBackFailure;
  switch (child.GetCode()) {
    case pp::amp::LinkErr::EndpointNotRegistered:
      return Failure::Of(Err::EndpointNotRegistered,
                         detail::AppendFrom("dial-back: endpoint not registered", "link", child.message));
    case pp::amp::LinkErr::DialTimeout:
      return Failure::Of(Err::Timeout, detail::AppendFrom("dial-back: dial timed out", "link", child.message));
    case pp::amp::LinkErr::ChannelOpenFailed:
      return Failure::Of(Err::ChannelFailed,
                         detail::AppendFrom("dial-back: channel open failed", "link", child.message));
    case pp::amp::LinkErr::DialInBackoff:
    case pp::amp::LinkErr::TooManyConcurrentDials:
    case pp::amp::LinkErr::MaxLinksReached:
    case pp::amp::LinkErr::Yielded: // yielding work gave way (Amp v9.19)
    case pp::amp::LinkErr::AssociationNotReady:
    case pp::amp::LinkErr::LinkNotFound:
    case pp::amp::LinkErr::NestedCarrierIncomplete:
    case pp::amp::LinkErr::HandshakeFailed:
    case pp::amp::LinkErr::TransportFailed:
    case pp::amp::LinkErr::DualDialLost:
      return Failure::Of(Err::LinkFailed, detail::AppendFrom("dial-back: link failed", "link", child.message));
    case pp::amp::LinkErr::VersionMismatch:
      return Failure::Of(
          Err::VersionMismatch,
          detail::AppendFrom("dial-back: the seed speaks another link version, update needed", "link", child.message));
    case pp::amp::LinkErr::Ok:
    case pp::amp::LinkErr::Generic:
      break;
  }
  return Failure::Of(Err::Generic, detail::AppendFrom("dial-back: link error", "link", child.message));
}

/** Public-routable (not private / loopback / link-local / CGNAT / multicast / test) address. */
static bool IsPublicEndpoint(const pp::adp::IpEndpoint& ep) {
  if (ep.family == pp::adp::IpEndpoint::Family::V4) {
    const uint32_t host_order = (static_cast<uint32_t>(ep.addr[0]) << 24) | (static_cast<uint32_t>(ep.addr[1]) << 16) |
                                (static_cast<uint32_t>(ep.addr[2]) << 8) | static_cast<uint32_t>(ep.addr[3]);
    return common::net::IsPublicIPv4(host_order);
  }
  return common::net::IsPublicIPv6(ep.addr.data());
}

bool DialBackTargetAllowed(const pp::adp::IpEndpoint& target, const pp::adp::IpEndpoint& observed) {
  if (target.family != observed.family) {
    return IsPublicEndpoint(target);
  }
  const size_t n = target.family == pp::adp::IpEndpoint::Family::V4 ? 4 : 8;
  return std::memcmp(target.addr.data(), observed.addr.data(), n) == 0;
}

} // namespace pp::mesh
