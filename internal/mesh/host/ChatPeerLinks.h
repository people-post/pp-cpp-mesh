#pragma once

// Internal to the mesh (v12; not installed): the chat port its reach, relays and connectivity dial and open through.
// Consumers open a protocol to a peer with MeshPort and read link state through it or the host's guest.

#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/LinkIdentity.h"
#include "common/CodedFailure.h"
#include "common/Error.h"
#include "mesh/host/MeshDialTypes.h"
#include "mesh/host/MeshPorts.h"
#include "mesh/l4/circuit/client/AmpCircuitHopRegistry.h"
#include "mesh/l4/circuit/client/CircuitClientCoordinator.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {

/**
 * Narrow peer-link port for feature chat/history/blob/circuit reach.
 * Implemented in mesh/host by wrapping Amp AmpRuntime (sole amp/link consumer).
 *
 * Affinity: Amp link-plane mutations run under AmpRuntime::io_mu_ (Drive/PostToIo).
 * AmpChatPeerLinks takes the same lock via WithIoLock for every call — Coordinator/UI
 * may read IsConnected safely. Prefer post_io for multi-step dial/circuit work; never
 * call Tick/Drive from L4 (exclusive Amp Drive — docs/THREADING.md).
 *
 * Prefer BindChannel / WhenChannelOpen / SnapshotByPeerId / IsReachable over raw PeerLink*.
 */
class IChatPeerLinks {
public:
  /**
   * Amp's `LinkErr`, code for code: the mesh's own `DialErr` and its kin (mesh/host/MeshDialTypes.h) under the port's
   * names.
   */
  using Err = DialErr;
  using Failure = DialFailure;
  using LinkRoe = DialRoe;
  using ChannelRoe = CodedRoe<uint32_t, Err>;
  using LinkCb = DialCb;
  using ChannelCb = std::function<void(ChannelRoe)>;
  using ProtocolHandler =
      std::function<void(pp::amp::LinkHandle handle, const std::string& remote_peer_id, uint32_t channel_id)>;

  /** Stable codes: Amp's `LinkErr` (above) — see docs/ERRORS.md § DialErr. */
  static bool IsAssociationNotReady(const Failure& failure) { return failure.GetCode() == Err::AssociationNotReady; }

  static bool IsDialInBackoff(const Failure& failure) { return failure.GetCode() == Err::DialInBackoff; }

  static bool IsEndpointNotRegistered(const Failure& failure) {
    return failure.GetCode() == Err::EndpointNotRegistered;
  }

  static bool IsVersionMismatch(const Failure& failure) { return failure.GetCode() == Err::VersionMismatch; }

  virtual ~IChatPeerLinks() = default;

  /**
   * The address a dial of `peer_id` tries now, which may be one booked behind on another peer's word (AppendEndpoint):
   * HeldMultiaddr for an address the key holds as its own.
   */
  virtual std::optional<std::string> PreferredMultiaddr(const std::string& peer_id) const = 0;
  /**
   * Amp's HeldMultiaddr (v10.3): PreferredMultiaddr's answer over the addresses each key holds as its own, an address
   * there by AppendEndpoint alone passed over. Default (fakes, which append nothing): PreferredMultiaddr.
   */
  virtual std::optional<std::string> HeldMultiaddr(const std::string& peer_id) const {
    return PreferredMultiaddr(peer_id);
  }
  virtual Roe<void> RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) = 0;
  /**
   * Replace dial candidates for `peer_key` (best-first). Amp's dial book probes with
   * short per-attempt timeouts. Default: reverse RegisterEndpoint so Preferred lands on multiaddrs.front().
   */
  virtual Roe<void> RegisterEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs) {
    if (multiaddrs.empty()) {
      return Error("amp dial book: no multiaddrs");
    }
    Roe<void> last = {};
    for (auto it = multiaddrs.rbegin(); it != multiaddrs.rend(); ++it) {
      last = RegisterEndpoint(peer_key, *it);
    }
    return last;
  }
  /**
   * As RegisterEndpoints, for addresses nobody proved for the peer (another peer's word: Amp's AddressProof::Unproven,
   * which never takes a proof back). Default: as RegisterEndpoints (a stand-in that keeps no proofs).
   */
  virtual Roe<void> RegisterUnprovenEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs) {
    return RegisterEndpoints(peer_key, multiaddrs);
  }
  /** As RegisterEndpoint, for an address nobody proved for the peer. Default: as RegisterEndpoint. */
  virtual Roe<void> RegisterUnprovenEndpoint(const std::string& peer_key, const std::string& multiaddr) {
    return RegisterEndpoint(peer_key, multiaddr);
  }

  /**
   * On the io lane: Amp's AppendEndpoint (v10.2), the address behind the key's candidates, unproven; true when added,
   * false when the key holds it already. Default (fakes): refused.
   */
  virtual Roe<bool> AppendEndpoint(const std::string& /*peer_key*/, const std::string& /*multiaddr*/) {
    return Error("amp dial book: no append");
  }
  /** On the io lane: Amp's RemoveEndpoint (v10.2), an appended address taken back. Default (fakes): nothing taken. */
  virtual bool RemoveEndpoint(const std::string& /*peer_key*/, const std::string& /*multiaddr*/) { return false; }
  /** On the io lane: Amp's KeepEndpoint (v10.3), an appended address kept as the key's own. Default: nothing kept. */
  virtual bool KeepEndpoint(const std::string& /*peer_key*/, const std::string& /*multiaddr*/) { return false; }

  virtual void EnsureAssociation(const std::string& peer_key, LinkCb on_complete) = 0;
  virtual void OpenChannel(const std::string& peer_key, const std::string& protocol_id, pp::amp::ChannelPolicy policy,
                           ChannelCb on_complete) = 0;
  virtual void EstablishNestedOverCarrier(const std::string& peer_key, std::shared_ptr<pp::amp::ChannelSession> carrier,
                                          bool initiator, LinkCb on_complete) = 0;
  /**
   * Carriers per tier (pp-cpp-amp v9.2): `carrier`, another bridge to the nested link's peer through the same hop, goes
   * to the nested link under `peer_key` for `tier` (Immediate or Leftover). The link owns it from here and closes it
   * when done; it is closed at once when the link cannot take it. Default (fakes): closed.
   */
  virtual void AddNestedCarrier(const std::string& peer_key, pp::amp::TrafficTier tier,
                                std::shared_ptr<pp::amp::ChannelSession> carrier) {
    (void)peer_key;
    (void)tier;
    if (carrier) {
      carrier->Close();
    }
  }
  /** Whether the nested link's peer takes carriers per tier; nullopt: no such link, or its offer has not come yet. */
  virtual std::optional<bool> NestedPeerTakesCarrierTiers(const std::string& peer_key) {
    (void)peer_key;
    return false;
  }
  /**
   * EnsureAssociation / OpenChannel over a link that is up now, never a new dial: refused EndpointNotRegistered with
   * `refused` when none is. The check and the use are one step on the io lane, so a link that went meanwhile is never
   * dialled again (DisclosureGatedPeerLinks: a peer outside the audience never learns our address from us), and the
   * caller never waits for the lane's turn. The association is answered by the link that is up (IsConnected: any
   * Connected link to the peer, relayed ones too) and starts nothing. Default (fakes, links with no lane):
   * IsConnected, then the answer or the plain open.
   */
  virtual void EnsureExistingAssociation(const std::string& peer_key, std::string refused, LinkCb on_complete) {
    if (on_complete) {
      on_complete(IsConnected(peer_key) ? LinkRoe()
                                        : LinkRoe(Failure::Of(Err::EndpointNotRegistered, std::move(refused))));
    }
  }
  virtual void OpenChannelOnExistingLink(const std::string& peer_key, const std::string& protocol_id,
                                         pp::amp::ChannelPolicy policy, std::string refused, ChannelCb on_complete) {
    if (!IsConnected(peer_key)) {
      if (on_complete) {
        on_complete(ChannelRoe(Failure::Of(Err::EndpointNotRegistered, std::move(refused))));
      }
      return;
    }
    OpenChannel(peer_key, protocol_id, std::move(policy), std::move(on_complete));
  }

  virtual void SetProtocolHandler(const std::string& protocol_id, ProtocolHandler handler) = 0;
  virtual void RemoveProtocolHandler(const std::string& protocol_id) = 0;

  virtual MeshPeerLinkSnapshot GetLinkSnapshot(const std::string& peer_key) const = 0;
  virtual pp::amp::LinkSnapshotEx SnapshotByPeerId(const std::string& peer_id) const = 0;
  /** A relay-carrier (nested) link to the peer is Connected — beside any direct one (A024). */
  virtual bool IsConnectedRelayed(const std::string& peer_id) const {
    (void)peer_id;
    return false;
  }
  virtual bool IsConnected(const std::string& peer_key) const = 0;
  virtual bool IsReachable(const std::string& peer_id) const = 0;
  /**
   * Any thread, with no io lock: GetLinkSnapshot, IsConnected and IsReachable as the io lane last published them (Amp's
   * AmpRuntime::PublishLinkState, which the host turns on): a registration or a link event is in the view at the end
   * of its turn, anything else within a housekeeping interval. On the lane's own thread they are the live reads. For a
   * thread that must not wait for the lane — a UI, inside a platform callback, the send path.
   * While nothing is published (a host that does not publish, or before the lane's first publish) they are the direct
   * reads, so nobody is told "unreachable" for want of a view. Default (fakes, links with no lane): the direct reads.
   */
  virtual MeshPeerLinkSnapshot PublishedLinkSnapshot(const std::string& peer_key) const {
    return GetLinkSnapshot(peer_key);
  }
  virtual bool PublishedIsConnected(const std::string& peer_key) const { return IsConnected(peer_key); }
  virtual bool PublishedIsReachable(const std::string& peer_id) const { return IsReachable(peer_id); }
  /** PreferredMultiaddr and IsConnectedRelayed, published as above. */
  virtual std::optional<std::string> PublishedPreferredMultiaddr(const std::string& peer_id) const {
    return PreferredMultiaddr(peer_id);
  }
  /** HeldMultiaddr, published as above. */
  virtual std::optional<std::string> PublishedHeldMultiaddr(const std::string& peer_id) const {
    return HeldMultiaddr(peer_id);
  }
  virtual bool PublishedIsConnectedRelayed(const std::string& peer_id) const { return IsConnectedRelayed(peer_id); }
  /**
   * A Connected link to the peer that is direct, not over a relay carrier: by PeerId, presence prefers the ADP link
   * when both exist (A024/A026); by a dial alias, its own link must not be a carrier. Published as above.
   */
  virtual bool PublishedIsConnectedDirect(const std::string& peer_key) const {
    const pp::amp::LinkSnapshotEx by_peer = SnapshotByPeerId(peer_key);
    if (by_peer.transport == pp::amp::TransportClass::Adp && by_peer.base.phase == pp::amp::PeerLinkPhase::Connected) {
      return true;
    }
    return IsConnected(peer_key) && !GetLinkSnapshot(peer_key).carrier_backed;
  }

  virtual void MarkWarm(const std::string& peer_key) = 0;
  /** Let the link go idle again (MarkWarm's undo). Default no-op for fakes. */
  virtual void ClearWarm(const std::string& /*peer_key*/) {}

  /** Clear Amp's dial-failure cooldown (default no-op for fakes). */
  virtual void ClearDialBackoff(const std::string& /*peer_key*/) {}
  /** Abort in-flight EnsureAssociation without arming a new backoff (default no-op). */
  virtual void AbortInflightDial(const std::string& /*peer_key*/) {}
  /**
   * On the io lane: the remote address of a direct link under `peer_key` that is dialling or in its handshake (not
   * connected, not over a carrier); none without one (default: none).
   */
  virtual std::optional<pp::adp::IpEndpoint> InflightDirectDial(const std::string& /*peer_key*/) const {
    return std::nullopt;
  }
  /**
   * Whether the Connected link to `peer_key` is alive (Amp `AmpRuntime::VerifyLink`): true at
   * once when heard from within `heard_within`, else after a probe's answer; false when it is
   * evicted as unresponsive (within ~2 s) or there is none. `done` runs on the IO strand, off this
   * call's stack. Default (fakes): true.
   */
  virtual void VerifyLink(const std::string& /*peer_key*/, std::chrono::milliseconds /*heard_within*/,
                          std::function<void(bool alive)> done) {
    if (done) {
      done(true);
    }
  }

  /**
   * Close the live link for this dial key / PeerId so the manager evicts it on the next Tick
   * and later dials use fresh dial-book candidates (peer changed network but the old link
   * still reads Connected). Default no-op for fakes.
   */
  virtual void DropLink(const std::string& /*peer_key*/) {}

  /**
   * Until the channel is open, or not by `deadline_ms` (steady_clock epoch ms): `done(false)` on a refusal at once.
   * AmpChatPeerLinks waits with AmpRuntime::AwaitChannelOpen for the time left (v12), which resets a channel still
   * opening at the deadline.
   */
  virtual void WhenChannelOpen(const std::string& peer_key, uint32_t channel_id, int64_t deadline_ms,
                               std::function<void(bool ok)> done) = 0;
  /**
   * Bind ChannelSession under strand lock; empty if link/mux missing.
   */
  virtual std::shared_ptr<pp::amp::ChannelSession> BindChannel(
      const std::string& peer_key, uint32_t channel_id, pp::amp::ChannelPolicy policy,
      pp::amp::ChannelSession::FrameHandler on_frame, pp::amp::ChannelSession::ClosedCallback on_closed = {}) = 0;
  /**
   * Bind a channel on the one link `link` names — what a ProtocolHandler must use for its inbound
   * channel: channels are numbered per link, and with two links to one peer (direct and relayed) the
   * peer's id names the other one. Empty when that link is gone.
   */
  virtual std::shared_ptr<pp::amp::ChannelSession> BindChannelOnLink(
      pp::amp::LinkHandle link, uint32_t channel_id, pp::amp::ChannelPolicy policy,
      pp::amp::ChannelSession::FrameHandler on_frame, pp::amp::ChannelSession::ClosedCallback on_closed = {}) = 0;
};

struct MeshChatDeps {
  MeshIoContext io;
  IChatPeerLinks& links;
};

struct MeshCircuitDeps {
  CircuitClientCoordinator& tunnel;
  AmpCircuitHopRegistry& hops;
  IChatPeerLinks& links;
};

/** Wrap Amp AmpRuntime under WithIoLock for feature-layer chat/circuit ports. */
std::unique_ptr<IChatPeerLinks> NewAmpChatPeerLinks(pp::amp::AmpRuntime& runtime);

} // namespace pp::mesh
