#pragma once

#include "mesh/types/AddressDisclosure.h"
#include "mesh/host/ChatPeerLinks.h"

#include <memory>
#include <string>
namespace pp::mesh {

/**
 * Peer links for product transports that talk to people (chat, attachments, history), limited to the
 * address-disclosure audience: a peer outside it is reached only over a link that already exists — no new dial,
 * so it never learns our address from us. Everything else passes through. Relays and seeds use the plain links (their
 * operators see addresses).
 */
class DisclosureGatedPeerLinks : public IChatPeerLinks {
public:
  /** `inner` and `gate` are not owned and outlive this. */
  DisclosureGatedPeerLinks(IChatPeerLinks& inner, const AddressDisclosureGate& gate);

  std::optional<std::string> PreferredMultiaddr(const std::string& peer_id) const override;
  std::optional<std::string> HeldMultiaddr(const std::string& peer_id) const override;
  Roe<void> RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) override;
  Roe<void> RegisterEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs) override;
  Roe<void> RegisterUnprovenEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs) override;
  Roe<void> RegisterUnprovenEndpoint(const std::string& peer_key, const std::string& multiaddr) override;
  Roe<bool> AppendEndpoint(const std::string& peer_key, const std::string& multiaddr) override;
  bool RemoveEndpoint(const std::string& peer_key, const std::string& multiaddr) override;
  bool KeepEndpoint(const std::string& peer_key, const std::string& multiaddr) override;
  void EnsureAssociation(const std::string& peer_key, LinkCb on_complete) override;
  void OpenChannel(const std::string& peer_key, const std::string& protocol_id, pp::amp::ChannelPolicy policy,
                   ChannelCb on_complete) override;
  void EstablishNestedOverCarrier(const std::string& peer_key, std::shared_ptr<pp::amp::ChannelSession> carrier,
                                  bool initiator, LinkCb on_complete) override;
  void AddNestedCarrier(const std::string& peer_key, pp::amp::TrafficTier tier,
                        std::shared_ptr<pp::amp::ChannelSession> carrier) override {
    inner_.AddNestedCarrier(peer_key, tier, std::move(carrier)); // through the relay, as the link it joins
  }
  std::optional<bool> NestedPeerTakesCarrierTiers(const std::string& peer_key) override {
    return inner_.NestedPeerTakesCarrierTiers(peer_key);
  }
  void EnsureExistingAssociation(const std::string& peer_key, std::string refused, LinkCb on_complete) override;
  void OpenChannelOnExistingLink(const std::string& peer_key, const std::string& protocol_id,
                                 pp::amp::ChannelPolicy policy, std::string refused, ChannelCb on_complete) override;
  void SetProtocolHandler(const std::string& protocol_id, ProtocolHandler handler) override;
  void RemoveProtocolHandler(const std::string& protocol_id) override;
  MeshPeerLinkSnapshot GetLinkSnapshot(const std::string& peer_key) const override;
  pp::amp::LinkSnapshotEx SnapshotByPeerId(const std::string& peer_id) const override;
  bool IsConnectedRelayed(const std::string& peer_id) const override;
  bool IsConnected(const std::string& peer_key) const override;
  bool IsReachable(const std::string& peer_id) const override;
  MeshPeerLinkSnapshot PublishedLinkSnapshot(const std::string& peer_key) const override;
  bool PublishedIsConnected(const std::string& peer_key) const override;
  bool PublishedIsReachable(const std::string& peer_id) const override;
  std::optional<std::string> PublishedPreferredMultiaddr(const std::string& peer_id) const override;
  std::optional<std::string> PublishedHeldMultiaddr(const std::string& peer_id) const override;
  bool PublishedIsConnectedRelayed(const std::string& peer_id) const override;
  bool PublishedIsConnectedDirect(const std::string& peer_key) const override;
  void MarkWarm(const std::string& peer_key) override;
  void ClearWarm(const std::string& peer_key) override;
  void ClearDialBackoff(const std::string& peer_key) override;
  void AbortInflightDial(const std::string& peer_key) override;
  std::optional<pp::adp::IpEndpoint> InflightDirectDial(const std::string& peer_key) const override;
  void DropLink(const std::string& peer_key) override;
  void WhenChannelOpen(const std::string& peer_key, uint32_t channel_id, int64_t deadline_ms,
                       std::function<void(bool ok)> done) override;
  std::shared_ptr<pp::amp::ChannelSession> BindChannelOnLink(
      pp::amp::LinkHandle link, uint32_t channel_id, pp::amp::ChannelPolicy policy,
      pp::amp::ChannelSession::FrameHandler on_frame, pp::amp::ChannelSession::ClosedCallback on_closed = {}) override;
  std::shared_ptr<pp::amp::ChannelSession> BindChannel(const std::string& peer_key, uint32_t channel_id,
                                                       pp::amp::ChannelPolicy policy,
                                                       pp::amp::ChannelSession::FrameHandler on_frame,
                                                       pp::amp::ChannelSession::ClosedCallback on_closed) override;

  /** A new dial to `peer_key` is allowed: in the audience, or a link to it is already up. */
  bool MayDial(const std::string& peer_key) const;

private:
  IChatPeerLinks& inner_;
  const AddressDisclosureGate& gate_;
};

} // namespace pp::mesh
