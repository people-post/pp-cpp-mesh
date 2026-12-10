#pragma once

#include "mesh/l4/circuit/CircuitBridgeTarget.h"
#include "mesh/host/MeshDialTypes.h"
#include "mesh/host/MeshPorts.h"
#include "mesh/l4/shared/L4ProtocolIds.h"
#include "mesh/l4/circuit/client/AmpCircuitHopRegistry.h"

#include "common/CodedFailure.h"
#include "common/Error.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>
namespace pp::mesh {

// Reach ports shared by every media client (calls, broadcast): which mesh keys are dialable /
// connected, and circuit / punch reach to a peer or hop. Feature-neutral (media-client-layers L002).

/** Dial registry surface for hop RegisterEndpoint / IsDialable. */
class IDialRegistry {
public:
  virtual ~IDialRegistry() = default;

  virtual Roe<void> RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) = 0;
  /**
   * Best-first candidate list (B28). Default reverse-registers so Preferred =
   * multiaddrs.front(); PeerSessionDialRegistry uses Amp RegisterEndpoints atomically.
   */
  virtual Roe<void> RegisterEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs) {
    if (multiaddrs.empty()) {
      return Error("dial registry: no multiaddrs");
    }
    Roe<void> last = {};
    for (auto it = multiaddrs.rbegin(); it != multiaddrs.rend(); ++it) {
      last = RegisterEndpoint(peer_key, *it);
    }
    return last;
  }
  virtual bool IsDialable(const std::string& peer_key) const = 0;
  /** PeerLink Connected — stricter than IsDialable (has_endpoint alone is not enough). */
  virtual bool IsConnected(const std::string& peer_key) const {
    (void)peer_key;
    return false;
  }
  /** Connected over a direct (ADP) link — IsConnected also counts a relay carrier link. */
  virtual bool IsConnectedDirect(const std::string& peer_key) const { return IsConnected(peer_key); }
  /** Connected over a direct link the punch made (Amp's LinkPathKind::Punched), whichever dial took it. */
  virtual bool IsConnectedPunched(const std::string& /*peer_key*/) const { return false; }
  /** A relay carrier link is Connected (whether or not a direct one is too). */
  virtual bool IsConnectedRelayed(const std::string& peer_key) const {
    return IsConnected(peer_key) && !IsConnectedDirect(peer_key);
  }
  /**
   * Kick ADP dial/handshake (Amp's codes, as the mesh's DialErr); optional for fakes. The types are the mesh's own
   * (v11.6, mesh/host/MeshDialTypes.h): `DialCb` is the type `IChatPeerLinks::LinkCb` names, so an override spelled
   * either way overrides this.
   */
  virtual void EnsureAssociation(const std::string& peer_key, DialCb on_done) {
    (void)peer_key;
    if (on_done) {
      on_done(DialFailure::Of(DialErr::Generic, "ensure association not available"));
    }
  }
  virtual std::optional<std::string> PreferredMultiaddr(const std::string& peer_key) const = 0;
  virtual void ClearDialBackoff(const std::string& peer_key) = 0;
  virtual void AbortInflightDial(const std::string& peer_key) = 0;
  /** Close the live link for peer_key so the next dial uses fresh candidates (B39: stale
   *  "connected" link after the peer changed network). Default no-op for fakes. */
  virtual void DropLink(const std::string& /*peer_key*/) {}
  virtual void ClearPeerCircuitHop(const std::string& peer_key) = 0;
  /** True when a nested circuit carrier hop (realtime protocol) is installed for the peer. */
  virtual bool HasPeerCircuitHop(const std::string& peer_key) const {
    (void)peer_key;
    return false;
  }
};

/** Why reaching a peer or hop through relays failed (docs/ERRORS.md). */
enum class CircuitReachErr : int32_t {
  Ok = 0,
  /** No circuit service (not started, shutting down). */
  Unavailable,
  /** No peer / hop given. */
  BadRequest,
  NoRelays,
  /** AbortPending. */
  Aborted,
  /** The relays left could not be tried (no address, undialable, the target itself). */
  RelayUnusable,
  RelayUnreachable,
  /** The relays refused (busy, scope). */
  RelayRefused,
  /** No relay had the target parked. */
  TargetNotReserved,
  TargetUnreachable,
  /** The relays did not answer in time, or the reach ran out of time. */
  Timeout,
  /** A tunnel came up; the link through it did not. */
  NestedFailed,
  /** The steps finished without a link. */
  NotConnected,
  PunchFailed,
  /** An upgrade with no circuit to upgrade. */
  NoCircuit,
  Generic,
};
using CircuitReachFailure = CodedFailure<CircuitReachErr>;
using CircuitReachRoe = CodedRoe<void, CircuitReachErr>;
using CircuitReachDone = std::function<void(CircuitReachRoe)>;

/** L3: circuit bridge fallback when hop PeerId is not directly dialable. */
class ICircuitHopReach {
public:
  virtual ~ICircuitHopReach() = default;
  /** Reach a media_relay hop (topology / prefetch). */
  virtual CircuitReachRoe TryEnsureHopReachable(const std::string& hop_peer_id) = 0;
  /** Prefer over sync when MeshPump + PostToIo are available. */
  virtual void TryEnsureHopReachableAsync(const std::string& hop_peer_id, CircuitReachDone on_done) {
    if (on_done) {
      on_done(TryEnsureHopReachable(hop_peer_id));
    }
  }
  /** Reach a peer (realtime protocol) when not directly dialable: circuit, then punch.
   *  `allow_circuit`: when false, punch only and wait for the peer to connect (the awaiting side
   *  of a reach — the reaching side builds the circuit to our seed reservation). */
  virtual CircuitReachRoe TryEnsurePeerReachable(const std::string& peer_key) = 0;
  virtual void TryEnsurePeerReachableAsync(const std::string& peer_key, CircuitReachDone on_done,
                                           bool allow_circuit = true) {
    (void)allow_circuit;
    if (on_done) {
      on_done(TryEnsurePeerReachable(peer_key));
    }
  }
  /**
   * TryEnsurePeerReachableAsync with what the peer told us (H013): `advertised_relays` are the relays
   * it holds reservations on, best first — a circuit tries them before its own ranking, and only they
   * earn a same-relay retry on `not registered`. A reach that cannot use them ignores them.
   */
  virtual void TryEnsurePeerReachableViaAsync(const std::string& peer_key, CircuitReachDone on_done, bool allow_circuit,
                                              std::vector<std::string> advertised_relays) {
    (void)advertised_relays;
    TryEnsurePeerReachableAsync(peer_key, std::move(on_done), allow_circuit);
  }
  /**
   * The circuit step of TryEnsurePeerReachableViaAsync alone: no punch after a miss. For a reach that
   * builds its circuit beside its own direct dial (PeerReachRequest::race_circuit) and punches only
   * once that dial is done. OK once the peer is Connected.
   */
  virtual void TryEnsureCircuitOnlyAsync(const std::string& peer_key, CircuitReachDone on_done,
                                         std::vector<std::string> advertised_relays) {
    TryEnsurePeerReachableViaAsync(peer_key, std::move(on_done), /*allow_circuit=*/true, std::move(advertised_relays));
  }
  /**
   * A relayed link to the peer even when a direct one is up (TX-only escalation, a call's relay
   * standby — k6): a circuit only, never a punch; OK once a relay carrier link is Connected.
   */
  virtual void TryEnsureRelayedAsync(const std::string& peer_key, CircuitReachDone on_done,
                                     CircuitStandbyPriority standby_priority = CircuitStandbyPriority::None) {
    (void)standby_priority;
    TryEnsurePeerReachableAsync(peer_key, std::move(on_done), /*allow_circuit=*/true);
  }
  /**
   * During a relayed call: punch toward the peer with the circuit's relay as introducer. OK once a
   * direct link to the peer is Connected — the call then moves onto it (make-before-break,
   * call-path-resilience k3) and the relay stays its fallback. Never demotes the circuit itself.
   */
  virtual void TryUpgradeToDirectAsync(const std::string& peer_key, CircuitReachDone on_done) {
    (void)peer_key;
    if (on_done) {
      on_done(CircuitReachFailure::Of(CircuitReachErr::Unavailable, "circuit upgrade not available"));
    }
  }
  /** Abort in-flight EnsureViaCircuit / punch chains (ConnectFailed / Leave / teardown). */
  virtual void AbortPending() {}
  /**
   * H011 L3.1b: last relay PeerId that completed a successful StartBridge Install.
   * Empty when none yet. Answerer park may prefer this as sticky.
   */
  virtual std::string LastGoodRelayPeerKey() const { return {}; }
};

/** Amp-only dial registry (IChatPeerLinks + AmpCircuitHopRegistry). */
class PeerSessionDialRegistry final : public IDialRegistry {
public:
  PeerSessionDialRegistry() = default;

  void SetAmpLinks(IChatPeerLinks* amp_links) { amp_links_ = amp_links; }
  void SetAmpCircuitHops(AmpCircuitHopRegistry* hops) { amp_hops_ = hops; }
  /** AmpRuntime::PostToIo — mutations must run on the Amp IO strand (MeshPump). */
  void SetPostIo(std::function<void(std::function<void()>)> post_io) { post_io_ = std::move(post_io); }

  Roe<void> RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    if (!amp_links_) {
      return Error("dial registry not available");
    }
    if (!IsAdpMultiaddr(multiaddr)) {
      return Error("dial registry not available");
    }
    auto run = [this, peer_key, multiaddr]() {
      if (!amp_links_) {
        return;
      }
      (void)amp_links_->RegisterEndpoint(peer_key, multiaddr);
      if (auto peer_id = PeerIdFromAdpMultiaddr(multiaddr); peer_id && *peer_id != peer_key) {
        (void)amp_links_->RegisterEndpoint(*peer_id, multiaddr);
      }
    };
    PostAmpIo(std::move(run));
    return {};
  }

  Roe<void> RegisterEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs) override {
    if (!amp_links_) {
      return Error("dial registry not available");
    }
    std::vector<std::string> adp;
    adp.reserve(multiaddrs.size());
    for (const std::string& ma : multiaddrs) {
      if (IsAdpMultiaddr(ma)) {
        adp.push_back(ma);
      }
    }
    if (adp.empty()) {
      return Error("dial registry not available");
    }
    auto run = [this, peer_key, adp]() {
      if (!amp_links_) {
        return;
      }
      (void)amp_links_->RegisterEndpoints(peer_key, adp);
      if (auto peer_id = PeerIdFromAdpMultiaddr(adp.front()); peer_id && *peer_id != peer_key) {
        (void)amp_links_->RegisterEndpoints(*peer_id, adp);
      }
    };
    PostAmpIo(std::move(run));
    return {};
  }

  // The reads below are what the io lane published (the live reads on the lane): a call plans its paths with them from
  // its owner, after every task, and must not wait for the lane's turn (pp-browser #816).
  bool IsDialable(const std::string& peer_key) const override {
    if (amp_links_) {
      if (amp_links_->PublishedLinkSnapshot(peer_key).has_endpoint) {
        return true;
      }
      // L3.25b: successful punch may leave a Connected PeerLink under PeerId before/without
      // a separate endpoint row — SoftMigrate should still treat that as direct-dialable.
      // A hop reached through a circuit is Connected too: by a link nested through it.
      if (amp_links_->PublishedIsConnected(peer_key)) {
        return true;
      }
    }
    return false;
  }

  bool IsConnected(const std::string& peer_key) const override {
    return amp_links_ && amp_links_->PublishedIsConnected(peer_key);
  }

  bool IsConnectedRelayed(const std::string& peer_key) const override {
    return amp_links_ && amp_links_->PublishedIsConnectedRelayed(peer_key);
  }

  bool IsConnectedDirect(const std::string& peer_key) const override {
    return amp_links_ && amp_links_->PublishedIsConnectedDirect(peer_key);
  }

  bool IsConnectedPunched(const std::string& peer_key) const override {
    if (!amp_links_) {
      return false;
    }
    const pp::amp::LinkSnapshotEx link = amp_links_->SnapshotByPeerId(peer_key);
    return link.base.phase == pp::amp::PeerLinkPhase::Connected && link.path_kind == pp::amp::LinkPathKind::Punched;
  }

  void EnsureAssociation(const std::string& peer_key, DialCb on_done) override {
    auto run = [this, peer_key, on_done = std::move(on_done)]() mutable {
      if (!amp_links_) {
        if (on_done) {
          on_done(DialFailure::Of(DialErr::Generic, "dial registry not available"));
        }
        return;
      }
      // An adapter: the link's codes, as they are.
      amp_links_->EnsureAssociation(peer_key, on_done ? std::move(on_done) : DialCb([](DialRoe) {}));
    };
    PostAmpIo(std::move(run));
  }

  std::optional<std::string> PreferredMultiaddr(const std::string& peer_key) const override {
    if (amp_links_) {
      if (auto amp_ma = amp_links_->PublishedPreferredMultiaddr(peer_key)) {
        return amp_ma;
      }
    }
    return std::nullopt;
  }

  void ClearDialBackoff(const std::string& peer_key) override {
    PostAmpIo([this, peer_key]() {
      if (amp_links_) {
        amp_links_->ClearDialBackoff(peer_key);
      }
    });
  }

  void AbortInflightDial(const std::string& peer_key) override {
    PostAmpIo([this, peer_key]() {
      if (amp_links_) {
        amp_links_->AbortInflightDial(peer_key);
      }
    });
  }

  void DropLink(const std::string& peer_key) override {
    PostAmpIo([this, peer_key]() {
      if (amp_links_) {
        amp_links_->DropLink(peer_key);
      }
    });
  }

  void ClearPeerCircuitHop(const std::string& peer_key) override {
    if (amp_hops_) {
      amp_hops_->Clear(peer_key, pp::amp::kAmpCircuitCarrierProtocolId);
    }
  }

  bool HasPeerCircuitHop(const std::string& peer_key) const override {
    return amp_hops_ && (static_cast<bool>(amp_hops_->Find(peer_key, pp::amp::kAmpCircuitCarrierProtocolId)) ||
                         amp_hops_->HasAny(peer_key));
  }

private:
  void PostAmpIo(std::function<void()> task) {
    if (!task) {
      return;
    }
    if (post_io_) {
      post_io_(std::move(task));
      return;
    }
    task();
  }

  IChatPeerLinks* amp_links_ = nullptr;
  AmpCircuitHopRegistry* amp_hops_ = nullptr;
  std::function<void(std::function<void()>)> post_io_;
};

} // namespace pp::mesh
