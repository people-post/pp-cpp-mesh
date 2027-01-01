#pragma once

#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AmpGuest.h"
#include "amp/link/LinkIdentity.h"
#include "amp/link/ProtocolPort.h"
#include "common/SerialExecutor.h"
#include "mesh/reach/PeerReachCoordinator.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>

namespace pp::mesh {

class MeshConnectivity;
class MeshHost;

/** What a reach's failure means to a port's caller (docs/HOST_API.md's PortOpenErr, Amp's). */
pp::amp::PortOpenErr PortOpenErrOf(PeerReachCoordinator::Err err);
/** The reach failure's name, as a port's failure message carries it ("… [NoEndpoint]"). */
const char* PeerReachErrName(PeerReachCoordinator::Err err);

/**
 * A channel a mesh port opened (v11.3), and the kind of link it is on — direct, punched or relayed — as it was when the
 * channel opened (Unknown: the link went before the answer). What the opens by link and class answer: a call's
 * control and media need to say which path they took.
 */
struct MeshPortChannel {
  pp::amp::PortChannel channel;
  PeerLinkKind kind = PeerLinkKind::Unknown;
};
using MeshPortOpenRoe = pp::CodedRoe<MeshPortChannel, pp::amp::PortOpenErr>;
using MeshPortOpenCb = std::function<void(MeshPortOpenRoe)>;

/**
 * A protocol to a peer: the mesh's half of the protocol port (Amp's `ProtocolPort` is the
 * other half, a protocol on a link). The same shape as Amp's: serve a protocol id, open it to a peer, warm a peer.
 * An open REACHES the peer first — direct dial, punch or relay circuit, with the bootstrap-seed park every product
 * reach needs (a same-LAN peer's private address is dialed only with it) — then opens through Amp's port by the
 * peer's PeerId, never by the link the reach found: Amp's port picks the peer's Connected link, a direct one over a
 * relayed one (Amp v7.5), so a channel opened while relayed stays on its link when a direct one lands later, and the
 * next open goes direct (the lab's L4).
 *
 * A port may carry a policy per channel class (v11.3, Amp v7.7's `PortPolicies`): a call's control and media share
 * one protocol id, told apart by the class each open carries. Serve binds each inbound channel with its class's policy
 * (`PortChannel::cls` says which) and refuses a class the port has none for; an open with a class uses its policy, one
 * without the first.
 *
 * Before reaching a peer it has no address for, an open (and Warm) looks the peer up in the DHT and registers what
 * its record holds (`MeshConnectivity::LookUpPeerFound`), as the host's policy says (`MeshHopPolicy::dht_lookup`,
 * docs/DHT.md § 8.4): `Early` before the reach and after a miss, `AfterMiss` only after a miss (a peer with nothing to
 * try is one at once), `Off` never; one lookup an open. An open toward a peer booked alone
 * (`IDialRegistry::BookBehind`, no address of its own) dials the booked address at once and looks the peer up beside
 * its reach instead (v16.38.0, docs/PEER_REACH.md § 4.2c); Warm, with no reach to look beside, looks it up first as any
 * peer with no address of its own. A lookup the DHT refuses here (its lookups in flight at their
 * cap, `ConcurrencyLimit`) is not looked at, never a miss of the peer: it does not count as the open's lookup, nothing
 * is kept against the peer, and the next reach asks again. Under `MeshHopPolicy::helper_as_carrier` Lower, the reach
 * after the open's own lookup walks the helper that found the peer after the other relays of its band
 * (`PeerReachRequest::relay_last_in_band`).
 *
 * Made by `MeshConnectivity::Port` (null when the mesh is not wired). A port belongs to one wiring: a rewire or a
 * stop (`Wire`, `ResetDialRegistry`, `InvalidateAsyncOps`, `ResetAfterMeshStop`, `Clear`) detaches it — its opens
 * in flight answer LinkGone, later opens answer LinkGone and Serve returns false. Make a new port after a rewire.
 * A detached port touches nothing of the mesh, so it may outlive it.
 *
 * Threading: Open, Warm and ClearWarm may be called from any thread (they post to the mesh's io lane); callbacks run
 * on the io lane (a detach answers the opens in flight inside its edge, on the lane when there is one). Serve and
 * StopServing are setup and teardown, as Amp's.
 */
class MeshPort : public std::enable_shared_from_this<MeshPort> {
public:
  ~MeshPort();
  MeshPort(const MeshPort&) = delete;
  MeshPort& operator=(const MeshPort&) = delete;

  const std::string& ProtocolId() const { return protocol_id_; }
  /** The default policy: the first (the only one of a port made with one). */
  const pp::amp::ChannelPolicy& Policy() const { return policies_.front(); }
  /** The policies, one per channel class (v11.3). */
  const pp::amp::PortPolicies& Policies() const { return policies_; }

  /**
   * Serve the protocol (Amp's port: each channel a peer opens arrives bound). False when another port of the runtime
   * serves it already, or when this port is detached.
   */
  bool Serve(pp::amp::ProtocolPort::Inbound on_inbound);
  /** Stop serving (those open stay with their holders). Idempotent; a detach does it. */
  void StopServing();
  bool IsServing() const;

  /**
   * Open the protocol to `peer_id` with the port's first policy: reach the peer, then open through Amp's port by its
   * PeerId. The session is bound with `handlers` at once; `done` is told once, on the io lane, within `within`: the
   * channel and the link's kind (v12: every open answers so), or one PortOpenErr for the whole open (the reach's
   * failures sorted as PortOpenErrOf says, the reach's name in the message). A peer with no address (none in the DHT
   * either), no link and no relay or introducer to find it through answers NoAddress at once.
   */
  void Open(const std::string& peer_id, std::chrono::milliseconds within, pp::amp::PortHandlers handlers,
            MeshPortOpenCb done);

  /**
   * Open the protocol on the one link `link` names, with class `cls`'s policy (v11.3): no reach — the link is up
   * already (a reach found it, or a peer's channel arrived on it). `done` is told once, on the io lane, within
   * `within`: the channel and the link's kind, or one PortOpenErr (a class this port has no policy for: Refused).
   */
  void Open(pp::amp::LinkHandle link, pp::amp::ChannelClass cls, std::chrono::milliseconds within,
            pp::amp::PortHandlers handlers, MeshPortOpenCb done);
  /**
   * Open the protocol to `peer_id` with class `cls`'s policy, reaching it as `request` says (v11.3): the caller's
   * knobs — mode (Reach or Await), exclude_direct, fresh_link, allow_punch, the standby priority, the advertised
   * relays, the await hold, race_circuit — go to the reach as they are; `peer_id` is its primary key, `request.keys`
   * add aliases. Then the open goes through Amp's port by PeerId (a direct link over a relayed one), except when
   * `request.exclude_direct`: then on the peer's relayed link, never a direct one (a relay-only path stays relayed;
   * none: Unreachable). `done` as the other opens', with the link's kind. An Await open does not answer NoAddress at
   * once for a peer with no address: the peer is the one reaching.
   *
   * ExistingLinkOnly (v12; PeerReachMode, the address-disclosure gate): on a link that is up, or NoAddress at once —
   * never a dial, a lookup, a punch or a circuit (a peer outside the audience: reaching it would disclose this node's
   * address). It opens on the link its reach found, which it keeps, and starts no dial: a link that goes before the
   * channel opens answers NoAddress too. A port opens by PeerId only (an account or other alias is the caller's to
   * resolve first).
   *
   * `request.role` (PeerReachRole) says whom the open is for. A Peer outside the host's direct-connections audience
   * (MeshHost::SetAddressDisclosure) is reached through a relay only and never looked up, and the open goes on the
   * link the reach settled on, never by key: a link that went before the open answers LinkGone, and nothing dials.
   * An open toward a relay, store, node, seed or other service states ThirdParty, and is reached as on any open. The
   * open with no request is a Peer's.
   */
  void Open(const std::string& peer_id, const PeerReachRequest& request, pp::amp::ChannelClass cls,
            std::chrono::milliseconds within, pp::amp::PortHandlers handlers, MeshPortOpenCb done);

  /**
   * Keep the peer's link up while idle (Amp's MarkWarm), and stop. Nothing once detached. Warm looks the peer up in
   * the DHT first when no address is known for it (as an open does), so a later open finds it dialable. `role` as an
   * open's (PeerReachRequest::role): a Peer outside the host's direct-connections audience is not looked up, and the
   * mark dials nothing (a link that is up stays warm).
   */
  void Warm(const std::string& peer_id, PeerReachRole role = PeerReachRole::Peer);
  void ClearWarm(const std::string& peer_id);

  /** Detached (by a rewire or a stop): every open answers LinkGone. */
  bool Detached() const;

  // What a transport reads before it opens (v12), from any thread: Amp's link-state reads (the guest's), which off
  // the lane answer as the lane last published while the host publishes link state (MeshHost::PublishLinkState), and
  // never wait for the lane's turn then. False, empty or a blank snapshot once detached.
  //
  // Safe across the mesh's stop (v14.9): each read holds the port's read gate for the whole read, and the stop's
  // MeshConnectivity::InvalidateAsyncOps waits for the reads in flight before the runtime can go. So a read may wait
  // for one thing only: the lane's turn, when the link state is not published (Amp's live read). The stop must not
  // hold the lane while it waits (it is an edge, never called from the lane).

  /**
   * The guest view of the node this port opens on, for work on the lane (dial registration, a task posted to it);
   * none once detached. It names the runtime without keeping it: good only until the port detaches. A reader off the
   * lane uses the port's reads below, which the stop waits for.
   */
  std::optional<pp::amp::AmpGuest> Guest() const;
  /** A link under `key` (a dial key or a PeerId) is Connected. */
  bool IsConnected(const std::string& key) const;
  /** A link to `peer_id` (direct or relayed) is Connected (AmpGuest::IsReachable). */
  bool IsReachable(const std::string& peer_id) const;
  /**
   * An address is in the dial book under `key` (its snapshot's has_endpoint), which may be one booked behind on another
   * peer's word (IDialRegistry::BookBehind): the snapshot's has_own_endpoint for one the key holds as its own.
   */
  bool HasEndpoint(const std::string& key) const;
  /**
   * The address a dial of `key` tries now, which may be one booked behind on another peer's word: HeldMultiaddr for an
   * address the key holds as its own.
   */
  std::optional<std::string> PreferredMultiaddr(const std::string& key) const;
  /**
   * The address the dial book holds for `key` as its own (v16.37; AmpGuest::HeldMultiaddr): an address there by a
   * booking alone is passed over, so an open booking changes nothing it answers.
   */
  std::optional<std::string> HeldMultiaddr(const std::string& key) const;
  /** `key`'s link phase, backoff and address, for a UI (AmpGuest::GetLinkSnapshot). */
  pp::amp::PeerLinkSnapshot LinkSnapshot(const std::string& key) const;
  /** Tests: this port's reach dials for `budget_ms` (PeerReachCoordinator::SetDialBudgetMsForTest). Any thread. */
  void SetReachDialBudgetMsForTest(int budget_ms);
  /** Tests: the reaches this port's opens have started (PeerReachCoordinator::Ensure). Any thread. */
  uint64_t ReachesStartedForTest() const;

private:
  friend class MeshConnectivity;
  struct Attempt;
  using AttemptPtr = std::shared_ptr<Attempt>;

  MeshPort(MeshConnectivity& connectivity, MeshHost& mesh, std::shared_ptr<pp::amp::ProtocolPort> amp,
           std::shared_ptr<pp::SerialExecutor> lane, std::string protocol_id, pp::amp::PortPolicies policies);

  /**
   * The wiring it was made for is going (MeshConnectivity's edges, on the lane while there is one): drop the reach
   * and Amp's port, answer the opens in flight LinkGone. Idempotent.
   */
  void Detach();
  /**
   * After Detach, on the thread that stops (never the lane): wait for the reads still in flight (`reads_in_flight_`).
   * A read that starts later sees the port detached and touches nothing; no read ever waits for this.
   */
  void DrainReads();
  /** A read through the guest, counted in flight for the whole read (the read gate); `none` once detached. */
  template <typename T, typename Read>
  T ReadThroughGuest(T none, const Read& read) const;

  /** Every open: arm its deadline and post it to the lane (or answer it at once: detached, stopped). */
  void Begin(const AttemptPtr& attempt, std::chrono::milliseconds within);
  /** On the lane: look the peer up when that is due, reach it, then open through Amp's port (by link: open at once). */
  void OpenOnLane(const AttemptPtr& attempt);
  /** On the lane: the reach is done (`attempt` not answered yet); open by PeerId (or link) within what is left. */
  void OpenThroughAmp(const AttemptPtr& attempt);
  /**
   * On the lane: a reach missed with what was given (addresses, named relays) and the DHT was not asked yet: ask it
   * once for a fresh record (a home's address changes when its router restarts; HR005), then reach once more. False
   * when that is not due (the caller answers the failure).
   */
  bool LookUpAfterMiss(const AttemptPtr& attempt, const PeerReachCoordinator::Failure& failure);
  /** On the lane: the reach missed: look the peer up after it (LookUpAfterMiss), else answer the failure. */
  void OnReachMissed(const AttemptPtr& attempt, const PeerReachCoordinator::Failure& failure);
  /**
   * On the lane, as the reach starts: watch for a dial to the peer that fails at a proved address
   * (MeshConnectivity::WatchDialMiss), when this open has not looked the peer up and its policy lets it.
   */
  void WatchDialMiss(const AttemptPtr& attempt);
  /**
   * On the lane: a dial to the peer failed at a proved address while the reach runs, or the reach is to a peer booked
   * alone (BookedAlone) and has just started: the lookup after a miss starts now, beside the reach (docs/DHT.md § 4.4;
   * docs/PEER_REACH.md § 4.2c). Refused here, or answered by nobody, it hands the open's lookup back,
   * once: the one at the reach's end walks. Its answer, when the reach missed meanwhile, says what follows
   * (LookUpAfterMiss). `booked_alone`: the dial book holds none of the peer's own addresses, so the record a lookup
   * registered last is a way again (MeshConnectivity::ReachTried::none_booked).
   */
  void LookUpBeside(const AttemptPtr& attempt, bool booked_alone = false);
  /** The reach after this open's own lookup: `helper` after the other relays of its band, when the policy is Lower. */
  void RankHelperAsCarrier(const AttemptPtr& attempt, const std::string& helper) const;
  /**
   * `peer_id` reached as `role` is held by the host's direct-connections audience: a Peer outside it
   * (IDialRegistry::AllowsDirect). Such a peer is never looked up, and an open toward it goes on its link.
   */
  bool HeldByAudience(const std::string& peer_id, PeerReachRole role) const;
  /**
   * On the lane: the peer has no address, the app's policy allows a DHT lookup (MeshHopPolicy), and the peer is not
   * held by the audience as `role` (HeldByAudience).
   */
  bool ShouldLookUp(const std::string& peer_id, PeerReachRole role) const;
  /**
   * For a peer with no address of its own (ShouldLookUp): a dial tries one booked behind (IDialRegistry::BookBehind).
   * An open that would look such a peer up first dials it at once and looks it up beside the reach (LookUpBeside).
   */
  bool BookedAlone(const std::string& peer_id) const;
  /** On the lane: the kind of `link` to `peer_id` now (Unknown: it went). */
  PeerLinkKind KindOf(const std::string& peer_id, pp::amp::LinkHandle link) const;
  /** On the lane: the peer's relayed (carrier) link, if one is up. */
  std::optional<pp::amp::LinkHandle> RelayedLinkOf(const std::string& peer_id) const;
  /** On the lane: the link an open by `peer_id` would use now (Amp's ConnectedLinkFor), if one is up. */
  std::optional<pp::amp::LinkHandle> ConnectedLinkOf(const std::string& peer_id) const;
  /**
   * On the lane: no address for the peer, no link to it, and no relay or introducer to find it through — the open
   * answers NoAddress at once instead of the reach waiting out its budget.
   */
  bool NothingToTry(const std::string& peer_id) const;
  /** On the lane: the port's reach coordinator, built from the connectivity's objects on first use. Null: detached. */
  PeerReachCoordinator* Reach();
  int64_t NowMs() const;
  void Forget(const AttemptPtr& attempt);

  const std::string protocol_id_;
  const pp::amp::PortPolicies policies_;
  const std::shared_ptr<pp::SerialExecutor> lane_;

  mutable std::mutex mu_;                      // a leaf: never held while calling out
  MeshConnectivity* connectivity_ = nullptr;   // mu_; null once detached
  MeshHost* mesh_ = nullptr;                   // mu_; null once detached
  std::shared_ptr<pp::amp::ProtocolPort> amp_; // mu_; null once detached
  std::unordered_set<AttemptPtr> pending_;     // mu_: the opens not answered yet
  bool detached_ = false;                      // mu_
  /**
   * The read gate: the reads (ReadThroughGuest) still in flight, counted under mu_ only while one starts or ends, never
   * across the read (the lane takes mu_ while holding the io lock, and a read may wait for that lock). DrainReads waits
   * for 0 on `reads_done_`. No read waits on it: a lock a waiting drain would hold readers back on (a shared_mutex
   * on libc++ or Windows) could close a cycle with a read made on the lane.
   */
  mutable int reads_in_flight_ = 0;            // mu_
  std::atomic<uint64_t> reaches_started_{0};   // ReachesStartedForTest
  mutable std::condition_variable reads_done_; // with mu_: reads_in_flight_ fell to 0

  /** The lane's: one reach coordinator per port, made on first Open, destroyed by Detach (or with the port). */
  std::unique_ptr<PeerReachCoordinator> reach_;
};

} // namespace pp::mesh
