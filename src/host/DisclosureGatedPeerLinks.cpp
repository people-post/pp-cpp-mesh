#include "mesh/host/DisclosureGatedPeerLinks.h"
#include "mesh/host/ChatPeerLinks.h"
namespace pp::mesh {
namespace {

constexpr const char* kNotDisclosed = "address not disclosed to this peer (privacy: direct connections)";

} // namespace

DisclosureGatedPeerLinks::DisclosureGatedPeerLinks(IChatPeerLinks& inner, const AddressDisclosureGate& gate)
    : inner_(inner), gate_(gate) {}

bool DisclosureGatedPeerLinks::MayDial(const std::string& peer_key) const {
  return gate_.AllowsDirect(peer_key) || inner_.IsConnected(peer_key);
}

std::optional<std::string> DisclosureGatedPeerLinks::PreferredMultiaddr(const std::string& peer_id) const {
  return inner_.PreferredMultiaddr(peer_id);
}

std::optional<std::string> DisclosureGatedPeerLinks::HeldMultiaddr(const std::string& peer_id) const {
  return inner_.HeldMultiaddr(peer_id);
}

Roe<void> DisclosureGatedPeerLinks::RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) {
  return inner_.RegisterEndpoint(peer_key, multiaddr); // booking an address discloses nothing
}

Roe<void> DisclosureGatedPeerLinks::RegisterEndpoints(const std::string& peer_key,
                                                      const std::vector<std::string>& multiaddrs) {
  return inner_.RegisterEndpoints(peer_key, multiaddrs);
}

Roe<void> DisclosureGatedPeerLinks::RegisterUnprovenEndpoints(const std::string& peer_key,
                                                              const std::vector<std::string>& multiaddrs) {
  return inner_.RegisterUnprovenEndpoints(peer_key, multiaddrs);
}

Roe<void> DisclosureGatedPeerLinks::RegisterUnprovenEndpoint(const std::string& peer_key,
                                                             const std::string& multiaddr) {
  return inner_.RegisterUnprovenEndpoint(peer_key, multiaddr);
}

Roe<bool> DisclosureGatedPeerLinks::AppendEndpoint(const std::string& peer_key, const std::string& multiaddr) {
  return inner_.AppendEndpoint(peer_key, multiaddr); // booking an address discloses nothing
}

bool DisclosureGatedPeerLinks::RemoveEndpoint(const std::string& peer_key, const std::string& multiaddr) {
  return inner_.RemoveEndpoint(peer_key, multiaddr);
}

bool DisclosureGatedPeerLinks::KeepEndpoint(const std::string& peer_key, const std::string& multiaddr) {
  return inner_.KeepEndpoint(peer_key, multiaddr);
}

void DisclosureGatedPeerLinks::EnsureAssociation(const std::string& peer_key, LinkCb on_complete) {
  if (gate_.AllowsDirect(peer_key)) {
    inner_.EnsureAssociation(peer_key, std::move(on_complete));
    return;
  }
  // Outside the audience: only over a link that is up, checked on the io lane where it is used (no wait for the lane's
  // turn here, and a link that went meanwhile is never dialled again).
  inner_.EnsureExistingAssociation(peer_key, kNotDisclosed, std::move(on_complete));
}

void DisclosureGatedPeerLinks::OpenChannel(const std::string& peer_key, const std::string& protocol_id,
                                           pp::amp::ChannelPolicy policy, ChannelCb on_complete) {
  if (gate_.AllowsDirect(peer_key)) {
    inner_.OpenChannel(peer_key, protocol_id, std::move(policy), std::move(on_complete));
    return;
  }
  // Opening a channel dials first when no link is up: outside the audience, an existing link only (as above).
  inner_.OpenChannelOnExistingLink(peer_key, protocol_id, std::move(policy), kNotDisclosed, std::move(on_complete));
}

void DisclosureGatedPeerLinks::EnsureExistingAssociation(const std::string& peer_key, std::string refused,
                                                         LinkCb on_complete) {
  inner_.EnsureExistingAssociation(peer_key, std::move(refused), std::move(on_complete)); // never dials
}

void DisclosureGatedPeerLinks::OpenChannelOnExistingLink(const std::string& peer_key, const std::string& protocol_id,
                                                         pp::amp::ChannelPolicy policy, std::string refused,
                                                         ChannelCb on_complete) {
  inner_.OpenChannelOnExistingLink(peer_key, protocol_id, std::move(policy), std::move(refused),
                                   std::move(on_complete));
}

void DisclosureGatedPeerLinks::EstablishNestedOverCarrier(const std::string& peer_key,
                                                          std::shared_ptr<pp::amp::ChannelSession> carrier,
                                                          const bool initiator, LinkCb on_complete) {
  // Over a relay carrier the peer sees the relay, not us.
  inner_.EstablishNestedOverCarrier(peer_key, std::move(carrier), initiator, std::move(on_complete));
}

void DisclosureGatedPeerLinks::SetProtocolHandler(const std::string& protocol_id, ProtocolHandler handler) {
  inner_.SetProtocolHandler(protocol_id, std::move(handler));
}

void DisclosureGatedPeerLinks::RemoveProtocolHandler(const std::string& protocol_id) {
  inner_.RemoveProtocolHandler(protocol_id);
}

MeshPeerLinkSnapshot DisclosureGatedPeerLinks::GetLinkSnapshot(const std::string& peer_key) const {
  MeshPeerLinkSnapshot snap = inner_.GetLinkSnapshot(peer_key);
  if (!MayDial(peer_key)) {
    snap.has_endpoint = false; // there is an address, but not one we may dial
    snap.has_own_endpoint = false;
  }
  return snap;
}

MeshPeerLinkSnapshot DisclosureGatedPeerLinks::PublishedLinkSnapshot(const std::string& peer_key) const {
  MeshPeerLinkSnapshot snap = inner_.PublishedLinkSnapshot(peer_key);
  // MayDial, from the published state: neither read waits for the lane.
  if (!gate_.AllowsDirect(peer_key) && !inner_.PublishedIsConnected(peer_key)) {
    snap.has_endpoint = false; // there is an address, but not one we may dial
    snap.has_own_endpoint = false;
  }
  return snap;
}

bool DisclosureGatedPeerLinks::PublishedIsConnected(const std::string& peer_key) const {
  return inner_.PublishedIsConnected(peer_key);
}

std::optional<std::string> DisclosureGatedPeerLinks::PublishedPreferredMultiaddr(const std::string& peer_id) const {
  return inner_.PublishedPreferredMultiaddr(peer_id); // as PreferredMultiaddr: booking an address discloses nothing
}

std::optional<std::string> DisclosureGatedPeerLinks::PublishedHeldMultiaddr(const std::string& peer_id) const {
  return inner_.PublishedHeldMultiaddr(peer_id);
}

bool DisclosureGatedPeerLinks::PublishedIsConnectedRelayed(const std::string& peer_id) const {
  return inner_.PublishedIsConnectedRelayed(peer_id);
}

bool DisclosureGatedPeerLinks::PublishedIsConnectedDirect(const std::string& peer_key) const {
  return inner_.PublishedIsConnectedDirect(peer_key);
}

bool DisclosureGatedPeerLinks::PublishedIsReachable(const std::string& peer_id) const {
  // As IsReachable, from the published state: a read dials nothing, so the gate may look at it too.
  if (!gate_.AllowsDirect(peer_id) && !inner_.PublishedIsConnected(peer_id)) {
    return false;
  }
  return inner_.PublishedIsReachable(peer_id);
}

pp::amp::LinkSnapshotEx DisclosureGatedPeerLinks::SnapshotByPeerId(const std::string& peer_id) const {
  return inner_.SnapshotByPeerId(peer_id);
}

bool DisclosureGatedPeerLinks::IsConnectedRelayed(const std::string& peer_id) const {
  return inner_.IsConnectedRelayed(peer_id);
}

bool DisclosureGatedPeerLinks::IsConnected(const std::string& peer_key) const {
  return inner_.IsConnected(peer_key);
}

bool DisclosureGatedPeerLinks::IsReachable(const std::string& peer_id) const {
  return MayDial(peer_id) ? inner_.IsReachable(peer_id) : false;
}

void DisclosureGatedPeerLinks::MarkWarm(const std::string& peer_key) {
  inner_.MarkWarm(peer_key);
}

void DisclosureGatedPeerLinks::ClearWarm(const std::string& peer_key) {
  inner_.ClearWarm(peer_key);
}

void DisclosureGatedPeerLinks::ClearDialBackoff(const std::string& peer_key) {
  inner_.ClearDialBackoff(peer_key);
}

void DisclosureGatedPeerLinks::AbortInflightDial(const std::string& peer_key) {
  inner_.AbortInflightDial(peer_key);
}

std::optional<pp::adp::IpEndpoint> DisclosureGatedPeerLinks::InflightDirectDial(const std::string& peer_key) const {
  return inner_.InflightDirectDial(peer_key);
}

void DisclosureGatedPeerLinks::DropLink(const std::string& peer_key) {
  inner_.DropLink(peer_key);
}

void DisclosureGatedPeerLinks::WhenChannelOpen(const std::string& peer_key, const uint32_t channel_id,
                                               const int64_t deadline_ms, std::function<void(bool ok)> done) {
  inner_.WhenChannelOpen(peer_key, channel_id, deadline_ms, std::move(done));
}

std::shared_ptr<pp::amp::ChannelSession> DisclosureGatedPeerLinks::BindChannel(
    const std::string& peer_key, const uint32_t channel_id, pp::amp::ChannelPolicy policy,
    pp::amp::ChannelSession::FrameHandler on_frame, pp::amp::ChannelSession::ClosedCallback on_closed) {
  return inner_.BindChannel(peer_key, channel_id, std::move(policy), std::move(on_frame), std::move(on_closed));
}

std::shared_ptr<pp::amp::ChannelSession> DisclosureGatedPeerLinks::BindChannelOnLink(
    const pp::amp::LinkHandle link, const uint32_t channel_id, pp::amp::ChannelPolicy policy,
    pp::amp::ChannelSession::FrameHandler on_frame, pp::amp::ChannelSession::ClosedCallback on_closed) {
  return inner_.BindChannelOnLink(link, channel_id, std::move(policy), std::move(on_frame), std::move(on_closed));
}

} // namespace pp::mesh
