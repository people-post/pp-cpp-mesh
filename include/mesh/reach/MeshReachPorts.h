#pragma once

#include "mesh/l4/circuit/CircuitBridgeTarget.h"
#include "mesh/host/MeshDialTypes.h"
#include "mesh/host/MeshPorts.h" // IsAdpMultiaddr and the link snapshot types
#include "mesh/l4/shared/L4ProtocolIds.h"
#include "mesh/l4/circuit/client/AmpCircuitHopRegistry.h"
#include "mesh/shared/PeerReachRole.h"

#include "common/CodedFailure.h"
#include "common/Error.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>
namespace pp::mesh {

// Reach ports shared by every media client (calls, broadcast): which mesh keys are dialable /
// connected, and circuit / punch reach to a peer or hop. Feature-neutral.

/**
 * An address booked behind a peer's dial candidates (IDialRegistry::BookBehind, v16.36). The booking ends once: at End,
 * when the handle goes, or when its time is up, whichever comes first. Move-only; a default one holds no booking.
 */
class DialBooking {
public:
  DialBooking() = default;
  explicit DialBooking(std::function<void()> end) : end_(std::move(end)) {}
  DialBooking(DialBooking&& other) noexcept : end_(std::exchange(other.end_, nullptr)) {}
  DialBooking& operator=(DialBooking&& other) noexcept {
    if (this != &other) {
      End();
      end_ = std::exchange(other.end_, nullptr);
    }
    return *this;
  }
  DialBooking(const DialBooking&) = delete;
  DialBooking& operator=(const DialBooking&) = delete;
  ~DialBooking() { End(); }

  /** End the booking now; a second End, or one after the booking's time ran out, does nothing. Any thread. */
  void End() {
    if (auto end = std::exchange(end_, nullptr)) {
      end();
    }
  }

private:
  std::function<void()> end_;
};

/** Dial registry surface for hop RegisterEndpoint / IsDialable. */
class IDialRegistry {
public:
  /** BookBehind's bounds: the longest a booking lasts, and how many are open at once on a registry and for one peer. */
  static constexpr std::chrono::milliseconds kBookBehindMost{60000};
  static constexpr std::size_t kBookBehindOpen = 64;
  static constexpr std::size_t kBookBehindPerPeer = 4;

  virtual ~IDialRegistry() = default;

  virtual Roe<void> RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) = 0;
  /**
   * Best-first candidate list. Default reverse-registers so Preferred = multiaddrs.front(); PeerSessionDialRegistry
   * uses Amp RegisterEndpoints atomically.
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
  /**
   * As RegisterEndpoints, for addresses nobody proved for the peer: another peer's word, or what the dial book held put
   * back (Amp's AddressProof::Unproven, which keeps a proof the key's address has and adds none). Default: as
   * RegisterEndpoints (a registry that keeps no proofs).
   */
  virtual Roe<void> RegisterUnprovenEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs) {
    return RegisterEndpoints(peer_key, multiaddrs);
  }
  /**
   * The key has an address to dial, or a connected link; the address may be one booked behind on another peer's word
   * (BookBehind): IsDialableByOwnAddress for one the key holds as its own.
   */
  virtual bool IsDialable(const std::string& peer_key) const = 0;
  /**
   * IsDialable, counting only an address the key's own record holds as its own (an address there by a booking alone
   * passed over), or a connected link (v16.37): an open booking changes nothing it answers. For a reader that skips
   * finding or registering an address when the key has one. Default: IsDialable (a registry that books nothing).
   */
  virtual bool IsDialableByOwnAddress(const std::string& peer_key) const { return IsDialable(peer_key); }
  /**
   * Whether this node may reach `peer_key` itself directly: dial it, punch toward it, or look it up (the host's
   * direct-connections audience, MeshHost::SetAddressDisclosure). False: a reach toward it as a PeerReachRole::Peer
   * starts nothing direct and goes through a relay. Asked only of a Peer, never of a ThirdParty. Default: yes.
   */
  virtual bool AllowsDirect(const std::string& /*peer_key*/) const { return true; }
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
   * (v12, mesh/host/MeshDialTypes.h).
   */
  virtual void EnsureAssociation(const std::string& peer_key, DialCb on_done) {
    (void)peer_key;
    if (on_done) {
      on_done(DialFailure::Of(DialErr::Generic, "ensure association not available"));
    }
  }
  /**
   * EnsureAssociation toward `peer_key` as `role` says (PeerReachRole). The two-argument form dials as a Peer: one
   * outside the host's audience is refused (DialErr::OutsideAudience) and nothing is dialled. A ThirdParty is dialled
   * whatever the audience. Default: the two-argument form (a registry that holds no audience).
   */
  virtual void EnsureAssociation(const std::string& peer_key, PeerReachRole role, DialCb on_done) {
    (void)role;
    EnsureAssociation(peer_key, std::move(on_done));
  }
  /**
   * The address a dial of `peer_key` tries now, which may be one booked behind on another peer's word (BookBehind):
   * HeldMultiaddr for an address the key holds as its own.
   */
  virtual std::optional<std::string> PreferredMultiaddr(const std::string& peer_key) const = 0;
  /**
   * The address the dial book holds for `peer_key` as its own (v16.37): PreferredMultiaddr's answer with every address
   * there by a booking alone passed over, so an open booking changes nothing it answers. For a reader that registers,
   * puts back or keeps an address as the key's. Default: PreferredMultiaddr (a registry that books nothing).
   */
  virtual std::optional<std::string> HeldMultiaddr(const std::string& peer_key) const {
    return PreferredMultiaddr(peer_key);
  }
  virtual void ClearDialBackoff(const std::string& peer_key) = 0;
  virtual void AbortInflightDial(const std::string& peer_key) = 0;
  /**
   * After `multiaddrs`, a peer's newer signed record, were registered for `peer_key`: a direct dial to it under way
   * at an address they cannot name is cut, and a fresh one starts at what the dial book holds (docs/PEER_REACH.md
   * § 4.4).
   * Default no-op for fakes.
   */
  virtual void CutDialNotNamed(const std::string& /*peer_key*/, const std::vector<std::string>& /*multiaddrs*/) {}
  /** Close the live link for peer_key so the next dial uses fresh candidates (stale
   *  "connected" link after the peer changed network). Default no-op for fakes. */
  virtual void DropLink(const std::string& /*peer_key*/) {}
  /**
   * Book `multiaddr` behind `peer_id`'s dial candidates, on another peer's word (v16.36; docs/PEER_REACH.md § 4.2c).
   * The address is put last, unproven: the address dialled first, a dial under way and the key's backoff stay as they
   * are. A peer the book does not hold is booked at this address alone.
   *
   * The booking ends at DialBooking::End, when the handle goes, or `most` after booking, whichever comes first.
   * Until then the address is the booking's alone: HeldMultiaddr and IsDialableByOwnAddress pass over it. At its end,
   * when this booking is what added it: another open booking of the same address for the peer, on the same links, whose
   * append has run on the io lane, takes it over (it is taken back at that one's end); else the address is kept as the
   * peer's own where the peer's direct link stands at it (the link's remote address, an IPv4-mapped one read as IPv4,
   * is this address), and taken back where it does not. An address registered or proved meanwhile, or taken among the
   * peer's own addresses, stays: it is not this booking's alone. A list of the peer's own addresses registered during
   * a booking takes the key's candidates, the booked address with them unless the list names it; the booking stays
   * open and counts, and its end takes nothing back. Taking back a peer's only address lets the peer go
   * from the dial book with its backoff, so a peer booked again right after a failed dial to its last booking is
   * dialled at once: this call's own bounds (kBookBehindOpen at once, kBookBehindPerPeer for one peer, each at most
   * kBookBehindMost) are what limit how often another peer's word makes this host dial an address.
   *
   * Refused: an address that is not an ADP address with an IP (a hostname is refused), or that does not name
   * `peer_id` (an empty one included); an address not usable from here, by the punch paths' rule (IsUsableAdpListen,
   * on the address as parsed, in any spelling: the unspecified address, loopback 127.0.0.0/8 and ::1, link-local
   * 169.254.0.0/16 and fe80::/10, 192.168.122.0/24; an IPv4-mapped address read as its IPv4 one); `most` of 0 or less
   * (a longer one is held to kBookBehindMost); a registry with kBookBehindOpen bookings open, or kBookBehindPerPeer for
   * this peer.
   *
   * The booking is returned before Amp's dial book takes the address, on the io lane: refused there (the peer's
   * candidates full, a new peer in a full book), it holds nothing and counts until its end. An end stops the counting
   * whatever the links; only the taking back needs the links it was made on. A reset of the registry with the
   * transport running ends the open bookings, as above; a booking open at the mesh's stop is not taken back. Any
   * thread. Default: refused.
   */
  virtual Roe<DialBooking> BookBehind(const std::string& /*peer_id*/, const std::string& /*multiaddr*/,
                                      std::chrono::milliseconds /*most*/) {
    return Error("dial registry: no booking behind");
  }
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

/** What a reach knows about how to reach the peer, for its circuit step (PeerReachRequest carries them). */
struct CircuitReachHints {
  /** The relays the peer says it holds reservations on, best first (PeerReachRequest::advertised_relays). */
  std::vector<std::string> advertised_relays;
  /**
   * A relay to try after the others of its band (PeerReachRequest::relay_last_in_band); empty: none. It only moves
   * that relay within the walk's order; it never drops it.
   */
  std::string last_in_band;
  /** Whom the reach is for (PeerReachRequest::role): the punch after a circuit miss punches toward it as that. */
  PeerReachRole role = PeerReachRole::Peer;
};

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
   * TryEnsurePeerReachableViaAsync with every hint a reach carries (CircuitReachHints). The reach coordinator calls
   * this one; by default it drops what the older call has no room for, so a reach that does not override it works
   * as before.
   */
  virtual void TryEnsurePeerReachableWithAsync(const std::string& peer_key, CircuitReachDone on_done,
                                               bool allow_circuit, CircuitReachHints hints) {
    TryEnsurePeerReachableViaAsync(peer_key, std::move(on_done), allow_circuit, std::move(hints.advertised_relays));
  }
  /** TryEnsureCircuitOnlyAsync with every hint a reach carries (as TryEnsurePeerReachableWithAsync). */
  virtual void TryEnsureCircuitOnlyWithAsync(const std::string& peer_key, CircuitReachDone on_done,
                                             CircuitReachHints hints) {
    TryEnsureCircuitOnlyAsync(peer_key, std::move(on_done), std::move(hints.advertised_relays));
  }
  /**
   * A relayed link to the peer even when a direct one is up (TX-only escalation, a call's relay
   * standby): a circuit only, never a punch; OK once a relay carrier link is Connected.
   */
  virtual void TryEnsureRelayedAsync(const std::string& peer_key, CircuitReachDone on_done,
                                     CircuitStandbyPriority standby_priority = CircuitStandbyPriority::None) {
    (void)standby_priority;
    TryEnsurePeerReachableAsync(peer_key, std::move(on_done), /*allow_circuit=*/true);
  }
  /**
   * During a relayed call: punch toward the peer with the circuit's relay as introducer. OK once a
   * direct link to the peer is Connected — the call then moves onto it (make-before-break)
   * and the relay stays its fallback. Never demotes the circuit itself. On the circuit's target
   * side (the peer dialed it; no hop here) the relays this host is parked on are tried in turn.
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

} // namespace pp::mesh
