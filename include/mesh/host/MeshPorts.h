#pragma once

#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/LinkIdentity.h"
#include "mesh/l4/circuit/client/AmpCircuitHopRegistry.h"
#include "mesh/l4/circuit/client/CircuitClientCoordinator.h"
#include "common/CodedFailure.h"
#include "common/Error.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pp::amp {
class MeshRuntime; // AmpRuntime (Amp v7.3); the class keeps this name until Amp v8, so it can be forward-declared
struct PeerLinkSnapshot;
} // namespace pp::amp

namespace pp::mesh {

/** Mesh-layer aliases for link UX (avoids feature → amp/link/Types.h). */
enum class MeshPeerLinkPhase {
  Unavailable,
  Idle,
  Dialing,
  Handshaking,
  Connected,
  Backoff,
};

struct MeshPeerLinkSnapshot {
  MeshPeerLinkPhase phase = MeshPeerLinkPhase::Unavailable;
  std::chrono::milliseconds backoff_remaining{0};
  std::string detail;
  bool has_endpoint = false;
  bool carrier_backed = false;
  std::string multiaddr;
};

MeshPeerLinkSnapshot ToMeshPeerLinkSnapshot(const pp::amp::PeerLinkSnapshot& snap);

using MeshWorkerPost = std::function<void(std::function<void()>)>;

struct MeshIoContext {
  /** Always empty under exclusive Amp Drive (MeshPump / harness Tick). AmpParkUntil only. */
  std::function<void()> io_pump;
  MeshWorkerPost post_worker;
  /** AmpRuntime::PostToIo — L4 SM / channel-open polls. */
  MeshWorkerPost post_io;
  /** AmpRuntime::PostAfter — Amp-clock deadlines (AmpScheduleUntilSettled preferred path). */
  std::function<void(std::chrono::milliseconds, std::function<void()>)> post_after;
  std::string local_peer_id;
  std::string listen_multiaddr;
};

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
   * Amp's `LinkErr`, code for code: the same names in the same order, so the same values.
   * MeshPorts.cpp asserts each value against Amp's and maps them by name (mesh/host/AmpLinkErr.h), so an
   * Amp code without a counterpart here fails the build (docs/ERRORS.md).
   */
  enum class Err : int32_t {
    Ok = 0,
    EndpointNotRegistered,
    DialInBackoff,
    TooManyConcurrentDials,
    MaxLinksReached,
    AssociationNotReady,
    LinkNotFound,
    NestedCarrierIncomplete,
    DialTimeout,
    HandshakeFailed,
    TransportFailed,
    DualDialLost,
    ChannelOpenFailed,
    /**
     * The peer speaks another wire or MSH version (Amp N032 / U5): it answered, and no dial reaches it until
     * one side updates — not a network failure. `message` says which version and who must update.
     */
    VersionMismatch,
    Generic,
  };

  using Failure = CodedFailure<Err>;
  using LinkRoe = CodedRoe<void, Err>;
  using ChannelRoe = CodedRoe<uint32_t, Err>;
  using LinkCb = std::function<void(LinkRoe)>;
  using ChannelCb = std::function<void(ChannelRoe)>;
  using ProtocolHandler =
      std::function<void(pp::amp::LinkHandle handle, const std::string& remote_peer_id, uint32_t channel_id)>;

  /** Stable codes: Amp's `LinkErr` (above) — see pp-browser docs/contracts/AMP-LINK-ERRORS.md. */
  static bool IsAssociationNotReady(const Failure& failure) { return failure.GetCode() == Err::AssociationNotReady; }

  static bool IsDialInBackoff(const Failure& failure) { return failure.GetCode() == Err::DialInBackoff; }

  static bool IsEndpointNotRegistered(const Failure& failure) {
    return failure.GetCode() == Err::EndpointNotRegistered;
  }

  static bool IsVersionMismatch(const Failure& failure) { return failure.GetCode() == Err::VersionMismatch; }

  virtual ~IChatPeerLinks() = default;

  virtual std::optional<std::string> PreferredMultiaddr(const std::string& peer_id) const = 0;
  virtual Roe<void> RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) = 0;
  /**
   * Replace dial candidates for `peer_key` (best-first). Amp's dial book probes with
   * short per-attempt timeouts (B28). Default: reverse RegisterEndpoint so Preferred
   * lands on multiaddrs.front().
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

  virtual void EnsureAssociation(const std::string& peer_key, LinkCb on_complete) = 0;
  virtual void OpenChannel(const std::string& peer_key, const std::string& protocol_id, pp::amp::ChannelPolicy policy,
                           ChannelCb on_complete) = 0;
  virtual void EstablishNestedOverCarrier(const std::string& peer_key, std::shared_ptr<pp::amp::ChannelSession> carrier,
                                          bool initiator, LinkCb on_complete) = 0;
  /**
   * EnsureAssociation / OpenChannel over a link that is up now, never a new dial: refused EndpointNotRegistered with
   * `refused` when none is. The check and the use are one step on the io lane, so a link that went meanwhile is never
   * dialled again (DisclosureGatedPeerLinks: a peer outside the audience never learns our address from us), and the
   * caller never waits for the lane's turn (pp-browser #816). Default (fakes, links with no lane): IsConnected, then the
   * plain call.
   */
  virtual void EnsureExistingAssociation(const std::string& peer_key, std::string refused, LinkCb on_complete) {
    if (!IsConnected(peer_key)) {
      if (on_complete) {
        on_complete(Failure::Of(Err::EndpointNotRegistered, std::move(refused)));
      }
      return;
    }
    EnsureAssociation(peer_key, std::move(on_complete));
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
   * thread that must not wait for the lane — a UI, inside a platform callback, the send path (pp-browser #816).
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
  /** Let the link go idle again (MarkWarm's undo; CR031 step 4b). Default no-op for fakes. */
  virtual void ClearWarm(const std::string& /*peer_key*/) {}

  /** Clear Amp's dial-failure cooldown (default no-op for fakes). */
  virtual void ClearDialBackoff(const std::string& /*peer_key*/) {}
  /** Abort in-flight EnsureAssociation without arming a new backoff (default no-op). */
  virtual void AbortInflightDial(const std::string& /*peer_key*/) {}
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
   * and later dials use fresh dial-book candidates (B39: peer changed network but the old link
   * still reads Connected). Default no-op for fakes.
   */
  virtual void DropLink(const std::string& /*peer_key*/) {}

  /**
   * Poll until mux channel is open or `deadline_ms` (steady_clock epoch ms).
   * AmpChatPeerLinks converts to Amp clock before AmpRuntime::WhenChannelOpen.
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

/** Returns true when `multiaddr` is a parseable ADP multiaddr. */
bool IsAdpMultiaddr(const std::string& multiaddr);

/** Extract PeerId from ADP multiaddr when present. */
std::optional<std::string> PeerIdFromAdpMultiaddr(const std::string& multiaddr);

/** UDP port from ADP multiaddr when parseable. */
std::optional<uint16_t> UdpPortFromAdpMultiaddr(const std::string& multiaddr);

/** Wrap Amp AmpRuntime under WithIoLock for feature-layer chat/circuit ports. */
std::unique_ptr<IChatPeerLinks> NewAmpChatPeerLinks(pp::amp::MeshRuntime& runtime);

} // namespace pp::mesh
