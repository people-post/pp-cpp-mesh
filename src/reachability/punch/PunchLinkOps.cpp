#include "mesh/reachability/punch/PunchLinkOps.h"

#include "amp/link/AdpMultiaddr.h"
#include "mesh/reachability/punch/PunchLogic.h"
namespace pp::mesh {

pp::amp::ChannelPolicy PunchJsonChannelPolicy(std::chrono::milliseconds read_timeout) {
  auto policy = pp::amp::ControlJsonChannelPolicy(read_timeout);
  policy.read_once = false;
  return policy;
}

std::chrono::milliseconds PunchRemainingTimeout(const std::chrono::steady_clock::time_point deadline) {
  const auto now = std::chrono::steady_clock::now();
  if (now >= deadline) {
    return std::chrono::milliseconds(1);
  }
  return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
}

PunchBurstResult ToPunchBurst(pp::amp::BurstDialResult r) {
  PunchBurstResult out;
  out.ok = r.ok;
  out.dialed = std::move(r.dialed);
  out.error = std::move(r.error);
  return out;
}

std::optional<std::string> ConnectedLinkKeyOfPeer(const pp::amp::AmpRuntime& runtime, const std::string& peer_id) {
  for (const auto prefer : {pp::amp::TransportClass::Adp, pp::amp::TransportClass::Carrier}) {
    const pp::amp::LinkSnapshotEx link = runtime.SnapshotByPeerId(peer_id, prefer);
    if (link.handle.valid() && link.base.phase == pp::amp::PeerLinkPhase::Connected) {
      return link.dial_key;
    }
  }
  const std::vector<pp::amp::LinkSnapshotEx> links = runtime.LinksOfPeer(peer_id);
  if (links.empty()) {
    return std::nullopt;
  }
  return links.front().dial_key;
}

void PublishIfPunchConnected(pp::amp::AmpRuntime& runtime, const std::string& known_peer_id, PunchBurstResult& burst) {
  std::string peer_id = known_peer_id;
  if (peer_id.empty() && !burst.dialed.empty()) {
    if (auto parsed = pp::amp::ParseAdpMultiaddr(burst.dialed)) {
      peer_id = parsed->peer_id;
    }
  }
  if (!burst.ok && PeerAlreadyConnectedDirect(runtime, peer_id)) {
    burst.ok = true;
  }
  if (!burst.ok) {
    return;
  }
  std::string winner = burst.dialed;
  if (winner.empty() && !peer_id.empty()) {
    if (auto ma = runtime.PreferredMultiaddr(peer_id)) {
      winner = *ma;
    }
  }
  // Last resort: any endpoint record whose peer_id matches the authenticated PeerId.
  if (winner.empty() && !peer_id.empty()) {
    if (const auto link_key = ConnectedLinkKeyOfPeer(runtime, peer_id)) {
      if (auto ma = runtime.PreferredMultiaddr(*link_key)) {
        winner = *ma;
      }
    }
  }
  if (winner.empty()) {
    return;
  }
  PublishPunchWinnerAddrs(runtime, peer_id, winner);
  burst.dialed = winner;
}

PunchFailure WrapPunchLinkFailure(const pp::amp::LinkFailure& child) {
  using Err = PunchErr;
  using Failure = PunchFailure;
  switch (child.GetCode()) {
    case pp::amp::LinkErr::EndpointNotRegistered:
      return Failure::Of(Err::EndpointNotRegistered,
                         detail::AppendFrom("punch: endpoint not registered", "link", child.message));
    case pp::amp::LinkErr::DialTimeout:
      return Failure::Of(Err::Timeout, detail::AppendFrom("punch: dial timed out", "link", child.message));
    case pp::amp::LinkErr::ChannelOpenFailed:
      return Failure::Of(Err::ChannelFailed, detail::AppendFrom("punch: channel open failed", "link", child.message));
    case pp::amp::LinkErr::DualDialLost:
      return Failure::Of(Err::PunchFailed, detail::AppendFrom("punch: dual-dial lost", "link", child.message));
    case pp::amp::LinkErr::DialInBackoff:
    case pp::amp::LinkErr::TooManyConcurrentDials:
    case pp::amp::LinkErr::MaxLinksReached:
    case pp::amp::LinkErr::Yielded: // yielding work gave way (Amp v9.19)
    case pp::amp::LinkErr::AssociationNotReady:
    case pp::amp::LinkErr::LinkNotFound:
    case pp::amp::LinkErr::NestedCarrierIncomplete:
    case pp::amp::LinkErr::HandshakeFailed:
    case pp::amp::LinkErr::TransportFailed:
      return Failure::Of(Err::LinkFailed, detail::AppendFrom("punch: link failed", "link", child.message));
    case pp::amp::LinkErr::VersionMismatch:
      return Failure::Of(Err::VersionMismatch,
                         detail::AppendFrom("punch: the introducer speaks another link version, update needed", "link",
                                            child.message));
    case pp::amp::LinkErr::Ok:
    case pp::amp::LinkErr::Generic:
      break;
  }
  return Failure::Of(Err::Generic, detail::AppendFrom("punch: link error", "link", child.message));
}

} // namespace pp::mesh
