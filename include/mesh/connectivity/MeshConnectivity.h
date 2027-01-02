#pragma once

#include "amp/L3/ChannelPolicy.h"
#include "common/Error.h"
#include "common/Module.h"
#include "mesh/types/MeshHopTypes.h"
#include "mesh/host/MeshHost.h"
#include "mesh/reach/PeerReachRecord.h"
#include "mesh/reach/CircuitRendezvousCoordinator.h"
#include "mesh/reach/MeshReachPorts.h"
#include "mesh/reach/PunchIntroducerWalk.h"
#include "mesh/shared/PendingDones.h"
#include "common/Lifetime.h"
#include "common/SerialExecutor.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
namespace pp::mesh {

class PeerSessionDialRegistry; // internal (mesh/reach/PeerSessionDialRegistry.h)

class MeshPort;

/**
 * What connectivity needs from the product. Hop candidates are not here: they are product policy
 * (contacts, directory, DHT, seeds) the app computes and pushes (`SetHopPolicy`) — the mesh never
 * calls into the app for them (docs/THREADING.md, rule 1).
 */
struct MeshConnectivityDeps {
  std::function<MeshHost*()> mesh;
  /** A peer listen addr was registered (LAN discovery bookkeeping). */
  std::function<void(const std::string& peer_id)> note_lan_peer_id;
  /** Without a dial registry: record one direct endpoint (delivery plane). */
  std::function<void(const std::string& key, const std::string& multiaddr)> register_direct_endpoint;
};

/** When a mesh port looks a peer with no known address up in the DHT (docs/DHT.md § 8.4). */
enum class MeshDhtLookup : uint8_t {
  /** Never. */
  Off,
  /** Only after a reach to it missed, or found nothing to try: not before the open, nor in Warm. */
  AfterMiss,
  /** Before the open, in Warm, and after a miss (today's). */
  Early,
};

/** Whether a port ranks the helper that found a peer lower as a relay for the reach after (docs/DHT.md § 8.4). */
enum class MeshHelperAsCarrier : uint8_t {
  /** As any relay. */
  Same,
  /** After the other relays of its band in the circuit's walk: reordered, never dropped. */
  Lower,
};

/**
 * Candidate policy as the app last pushed it (read on the Amp IO strand): one list, in the app's
 * order, each candidate with the roles it may play (docs/PEER_REACH.md § 3.3). Self / target are
 * filtered by the mesh.
 */
struct MeshHopPolicy {
  std::vector<MeshHopCandidate> candidates;
  /**
   * Relays that worked for this node lately, best first — what SetOnRelayChosen and SetOnRelayParked
   * reported, kept by the app across restarts (the mesh remembers nothing past one). The park dials them before the
   * others in their band (seeds, then other relays) and the rest after them, staggered as always: a
   * node that just started goes first to the relay that worked last, not to whichever seed is listed
   * first. Empty (the default): the policy's order.
   */
  std::vector<std::string> last_good_relays;
  /**
   * A mesh port's open and Warm look a peer with no known address up in the DHT first (v11.3; `LookUpPeer`). The app
   * turns it off where it wants no lookups (asking the DHT tells its nodes whom this node looks for). On by default.
   * False is `dht_lookup` Off whatever that says (until the next major, when this goes).
   */
  bool dht_peer_lookup = true;
  /**
   * When a mesh port looks a peer up (docs/DHT.md § 8.4): `AfterMiss` asks the DHT, and so a helper, only when the
   * peer's known addresses and relays did not answer, so a helper learns fewer targets.
   */
  MeshDhtLookup dht_lookup = MeshDhtLookup::Early;
  /**
   * The reach that follows a port's own lookup, when a helper found the peer: `Lower` moves that helper after the other
   * relays of its band in the circuit's walk, so the same node does not see both the lookup and the connection: only a
   * move, the helper stays in the walk. The helper is matched by its PeerId (PeerLookUp::helper). The consumer chooses.
   */
  MeshHelperAsCarrier helper_as_carrier = MeshHelperAsCarrier::Same;

  /** `dht_lookup` as in force: Off when `dht_peer_lookup` is false. */
  MeshDhtLookup DhtLookupInForce() const { return dht_peer_lookup ? dht_lookup : MeshDhtLookup::Off; }

  /** Those allowed `role`, in the policy's order. */
  std::vector<MeshHopCandidate> WithRole(uint32_t role) const;
  /** The rendezvous surface (contacts ∪ directory ∪ DHT ∪ seeds, as the app allows). */
  std::vector<MeshHopCandidate> Rendezvous() const { return WithRole(kReachRoleRendezvous); }
  /** The bootstrap seeds a park waits on. */
  std::vector<MeshHopCandidate> Seeds() const { return WithRole(kReachRoleSeed); }
  /** Introducers: contacts, then the others (seeds), each in the policy's order. */
  MeshPunchIntroducers Introducers() const;
};

/**
 * This node's mesh, as its consumers need it (local PeerId, listen / advertise addrs, relay and
 * punch availability) — published by the owner while wired, empty otherwise, so consumers on other
 * owners never read the MeshHost the product hub may be tearing down.
 */
struct MeshLocalView {
  bool amp_up = false;
  std::string local_peer_id;
  std::string amp_listen_multiaddr;
  std::vector<std::string> advertised_listen_multiaddrs;
  bool media_relay_started = false;
  /**
   * This host serves the media relay: its server is started and takes new work (quotes, attaches). Republished as
   * that changes, not only on the periodic refresh.
   */
  bool media_relay_serving = false;
  bool punch_started = false;
  std::vector<std::string> punch_candidate_addrs;
  /** Relays holding a reservation for this node (sorted): what a callee advertises (H013). */
  std::vector<std::string> parked_relays;
};

/**
 * Reaching peers over the mesh, for every product consumer (calls, broadcast, and messaging in
 * time): the dial registry + peer listen book, circuit / service reach, and the reach pieces it is
 * built from — `PunchIntroducerWalk` (punch step) and `CircuitRendezvousCoordinator` (relay surface
 * for dialing, and parking so this node is reachable). Composition and lifecycle only: reach
 * mechanics live in `reach/` and `reachability/`. Media is not here — the media_relay client lives in `MeshMediaRelay`,
 * which builds on this.
 *
 * The owner sequences rewires: dependents holding `Dial()` / `CircuitReach()` must be detached
 * before `Wire`, `ResetDialRegistry`, `ResetAfterMeshStop` or teardown replace them. The ports it
 * makes (`Port`) are detached by those edges themselves (and by `InvalidateAsyncOps`). The owner runs
 * `ResetAfterMeshStop` (once the mesh stopped) or `Clear` before the object goes; the destructor runs `Clear` for an
 * owner that did not, after ending everything it posted.
 *
 * Threading (docs/THREADING.md): its state lives on the wired mesh's io lane
 * (`MeshHost::IoLane`), next to the Amp state it drives; unwired, on the caller of an edge.
 * Lifecycle edges (deps, hooks, Wire / Reset / Clear, test path) run there and the caller waits
 * (`RunEdge`: serialized among themselves; callers are the app's threads, never the lane). Listen
 * registrations, local-view refreshes and relay-chosen notices post there (dropped if the mesh they
 * were posted for is gone by then); the listen book, local view and policy are read as published
 * snapshots. The candidate policy is the app's, pushed from any thread (`SetHopPolicy`), never
 * evaluated here. The relay-chosen consumer hook runs on the lane — consumers hop to their own
 * thread. The object accessors (`Dial` / `CircuitReach` / `Lane`) are read by consumers at their
 * bind points, between rewire edges. Async callbacks that capture `this` (and the rendezvous coordinator's) are dropped
 * after `InvalidateAsyncOps`; a callback a caller handed in is answered instead (a port's opens LinkGone, `LookUpPeer`
 * false).
 */
class MeshConnectivity : public Module {
public:
  using SignalingPunchFn = PunchIntroducerWalk::SignalingPunchFn;

  MeshConnectivity();
  ~MeshConnectivity() override;
  MeshConnectivity(const MeshConnectivity&) = delete;
  MeshConnectivity& operator=(const MeshConnectivity&) = delete;

  void SetDeps(MeshConnectivityDeps deps);
  /** Last-resort punch through a consumer's own signaling when Amp introducers are exhausted (H012). */
  void SetSignalingPunch(SignalingPunchFn punch);
  /**
   * Any thread: the app's candidate policy, computed off the mesh's threads; it replaces the last
   * one. The app pushes again whenever its inputs change (and periodically for those that change
   * without notice); it survives Wire / Reset.
   */
  void SetHopPolicy(MeshHopPolicy policy);
  /** Any thread: the policy the IO side sees. */
  std::shared_ptr<const MeshHopPolicy> HopPolicy() const;
  /**
   * Recompute the local view on the owner now (reachability changed the advertised addrs). Also
   * refreshed at Wire, as its parked relays or its media relay serving change, and every few seconds while wired.
   */
  void RefreshLocalView();
  /** Any thread: this node's mesh as of the owner's last refresh (empty when not wired). */
  std::shared_ptr<const MeshLocalView> LocalView() const;
  /**
   * H012 signaling punch: burst toward `peer_addrs` for `window_ms`. Runs on the owner (reads the
   * mesh there, only while wired); `on_done` once, on whichever thread the punch completes — or with an error inside
   * the edge that invalidates the wiring while it is pending (v12.0.1: never dropped).
   */
  void SignalingPunchBurstAsync(std::vector<std::string> peer_addrs, int window_ms,
                                std::function<void(Roe<void>)> on_done);
  /** Circuit reach chose a rendezvous relay (H011: calls announce it to the call peer). */
  void SetOnRelayChosen(std::function<void(const std::string& relay_peer_id)> callback);
  /**
   * A relay took this node's reservation, one it did not hold there (v14.3; a renewal is not told). Told on the mesh's
   * lane: hop off it before any wait. An app keeps these with the chosen ones (MeshHopPolicy::last_good_relays), so a
   * node that only parks — it dials no circuits — also starts where it worked last, ahead of relays that are gone.
   */
  void SetOnRelayParked(std::function<void(const std::string& relay_peer_id)> callback);

  /**
   * (Re)create the dial registry and circuit reach from the running mesh; arm re-park. Rewired onto another mesh
   * without a reset, it detaches the old mesh's ports on the old lane and waits on the caller for their reads in flight.
   */
  void Wire();
  /** Tests / harness without MeshHost objects: use these instead (not owned), reach running on `lane`. */
  void BindTestPath(IDialRegistry* dial, ICircuitHopReach* circuit_reach,
                    std::shared_ptr<pp::SerialExecutor> lane = nullptr);
  /**
   * Drop async callbacks, relay-chosen notices and the re-park listener (mesh stop / teardown); detach the ports and
   * answer the lookups still pending (false), inside the edge. Then, on the caller, wait for the ports' reads still
   * in flight (MeshPort's read gate, v14.9), so none reaches the runtime the mesh's stop frees next. A read waits at
   * most for the lane's turn (unpublished link state), so the caller must not hold the lane: never call it from there.
   */
  void InvalidateAsyncOps();
  /**
   * Dial registry (capability refresh); Wire makes a new one. Its open bookings (IDialRegistry::BookBehind) end first,
   * while the links are set: what each added is taken back unless the peer's direct link stands at it.
   */
  void ResetDialRegistry();
  /** After the mesh stopped: dial registry and circuit reach (they referenced its links / tunnel). */
  void ResetAfterMeshStop();
  /**
   * Everything, including the listen book (owner teardown). Like InvalidateAsyncOps, it waits on the caller for the
   * ports' reads still in flight once its edge is done; never call it from the lane.
   */
  void Clear();

  IDialRegistry* Dial() const;
  ICircuitHopReach* CircuitReach() const;
  /** The wired mesh's `work` executor (null when not wired: inline), for objects built on this. */
  std::shared_ptr<pp::Executor> WorkExecutor() const { return work_; }
  /** The wired mesh's io lane, where reach runs (`PeerReachPorts`); null when not wired. */
  std::shared_ptr<pp::SerialExecutor> Lane() const { return test_lane_ ? test_lane_ : StateLane(); }
  /**
   * A lifecycle edge of an object built on this one (`MeshMediaRelay`): runs where this one's state
   * lives — the wired mesh's io lane, else the caller — while the caller waits. Never from the lane.
   */
  void RunEdge(const std::function<void()>& task);
  /** The mesh it wires from (null when none); for objects built on this (`MeshMediaRelay`). */
  MeshHost* Mesh() const { return mesh(); }

  /**
   * A protocol to a peer (`MeshPort`, the mesh's half of the protocol port): serve `protocol_id`, open it to a peer by
   * PeerId (reached first: dial, punch or relay, with the bootstrap-seed park), warm a peer. Null when not wired (no
   * mesh, or Amp down). The port belongs to this wiring: `Wire`, `ResetDialRegistry`, `InvalidateAsyncOps`,
   * `ResetAfterMeshStop` and `Clear` detach it (its opens answer LinkGone) — make a new one after a rewire. Setup: an
   * app thread, never the lane (an edge).
   */
  std::shared_ptr<MeshPort> Port(const std::string& protocol_id, pp::amp::ChannelPolicy policy);
  /**
   * The same with a policy per channel class (v11.3, Amp v7.7): a call's control and media on one protocol id. Each
   * class at most once; the first is the default. Null as above, and for no policy at all.
   */
  std::shared_ptr<MeshPort> Port(const std::string& protocol_id, pp::amp::PortPolicies policies);

  /**
   * Liveness of the objects handed out to consumers' async work (dial registry, circuit reach, and
   * `MeshMediaRelay`'s relay client): bumped on the owner before any of them is replaced or freed.
   */
  pp::Lifetime::Token ObjectsToken() const { return objects_.token(); }
  uint64_t ObjectsSnapshot() const { return objects_.Snapshot(); }
  /** Owner: one of the handed-out objects is about to be replaced (`MeshMediaRelay`'s relay client). */
  void InvalidateObjects() { objects_.Invalidate(); }

  // --- peer listen book ---------------------------------------------------------------------
  /**
   * Rank, merge and register a peer's listen multiaddrs under `key` (account id or PeerId), on the
   * owner. `on_registered` once (on the owner) gets the PeerId of the best dialable addr (empty when none
   * was dialable, or inside the edge that invalidates the wiring while it is pending: v12.0.1, never dropped).
   */
  void RegisterPeerListenMultiaddrs(const std::string& key, const std::vector<std::string>& multiaddrs,
                                    std::function<void(const std::string& peer_id)> on_registered = {});
  /**
   * What each key's registrations said, for ranking (not what is dialled): at most kMaxListenAddressesPerKey addresses
   * a key, oldest first, an address said again moving to the newest end; a registration's addresses go in worst first,
   * so past the cap the worst of the oldest go first. At most kMaxListenBookKeys keys, a new key past them taking the
   * place of the key registered longest ago. A key that leaves the book leaves its dial endpoints as they are.
   */
  using ListenBook = std::unordered_map<std::string, std::vector<std::string>>;
  static constexpr size_t kMaxListenAddressesPerKey = 16;
  static constexpr size_t kMaxListenBookKeys = 1024;
  /** Any thread: the book as of the owner's last registration that changed it (one that changes nothing publishes no
   * new book). */
  std::shared_ptr<const ListenBook> PeerListenBook() const;
  /**
   * Find `peer_id` in the DHT when no address is known for it, and register what its record holds as
   * RegisterPeerListenMultiaddrs does (v11.3): a product's prefetch before an invite, now the mesh's. A mesh port's
   * open and Warm do it themselves (`MeshHopPolicy::dht_lookup`); this is the same step for a caller with no port
   * (it does not read that policy). `done(known)` once, on the io lane (on the caller when unwired): true when the peer
   * is connected or dialable already, or has an address now; false when no address was learned — the DHT is not
   * running, found nothing, or refused the lookup here at its cap (`ConcurrencyLimit`), the mesh is not wired, or the
   * wiring was invalidated or the mesh stopped before the lookup ended (v11.4.1: never dropped; `InvalidateAsyncOps`,
   * `ResetAfterMeshStop`, `Clear` and a rewire answer those still pending, inside their edge). Any thread.
   */
  void LookUpPeer(const std::string& peer_id, std::function<void(bool known)> done = {});
  /** What LookUpPeerFound answers. */
  struct PeerLookUp {
    /** As LookUpPeer's `known`. */
    bool known = false;
    /**
     * No lookup ran: the DHT refused it here, its lookups in flight at their cap (`ConcurrencyLimit`). No word on the
     * peer and no miss: nothing is kept against it, and the next reach asks again.
     */
    bool not_looked = false;
    /**
     * The helper whose answer carried the record (DhtFindPeerResult::helper) by the PeerId of the link its dial key
     * reaches, as a relay is keyed (the key itself when no link is known for it); empty if none.
     */
    std::string helper;
    /**
     * LookUpPeerAfterMiss: the DHT found nothing newer than the record it held, the one the failed dial came from
     * (DhtFindPeerResult::nothing_newer). `known` is false and nothing is registered: the address that failed is not
     * dialled again for it.
     */
    bool nothing_newer = false;
    /**
     * The lookup ran and had no word on the peer: nobody it asked answered (or it had nobody to ask; DHT.md § 4.4: such
     * a walk keeps no miss and spends no minute). `known` is false. A port's lookup beside its reach hands the open's
     * lookup back once then.
     */
    bool nobody_answered = false;
  };
  /** LookUpPeer, answering what it learned beside `known`. */
  void LookUpPeerFound(const std::string& peer_id, std::function<void(PeerLookUp)> done);
  /**
   * LookUpPeerFound after a reach to `peer_id` missed (docs/DHT.md § 4.4): a peer dialable already is looked up all
   * the same (what it was dialable at just failed), through AmpDhtProtocol::FindPeerAfterMiss, so the record the
   * DHT held does not answer; a newer one is registered as LookUpPeerFound registers, else `nothing_newer`.
   */
  void LookUpPeerAfterMiss(const std::string& peer_id, std::function<void(PeerLookUp)> done);
  /**
   * What the reach that missed tried: since when (PeerReachRecord::NowMs), the relays it had for the peer, and whether
   * its dials found the peer's key out of the dial book (PeerReachCoordinator::DialsSeen::none_booked).
   */
  struct ReachTried {
    int64_t since_ms = 0;
    std::vector<std::string> relays;
    bool none_booked = false;
  };
  /**
   * LookUpPeerAfterMiss for a reach that tried `tried`: a record held that names no way but those this reach tried here
   * (the addresses the peer reach record's last failed dial tried, PeerReachFacts::dial_failed_at, and every address
   * this host's dials went to and failed at, PeerReachFacts::dial_tried, since `tried.since_ms`; the relays
   * `tried.relays`) was dialled in effect, and the walk looks past it (docs/DHT.md § 4.4). Read once the peer's failed
   * dial is closed (PeerReachRecord::DialClosing), at most 200 ms on. With `tried.none_booked`, the record a lookup
   * registered last was not dialled either (the dial book let the key go): it is registered again as any other; so it
   * is when the dial book holds none of the peer's own addresses at the lookup (the peer booked alone, v16.38.0). A
   * reach that tried only a circuit, its peer never booked (a record naming relays alone), reads none_booked too; the
   * record is still looked past when its relays are the ones `tried.relays` names.
   */
  void LookUpPeerAfterMiss(const std::string& peer_id, ReachTried tried, std::function<void(PeerLookUp)> done);
  /**
   * Tests: each LookUpPeerAfterMiss from now on is handed to `hold` as `go` and starts only when the test calls it
   * (any thread, at most once, while this lives); none (empty) lets them run at once again. Any thread.
   */
  void HoldLookUpsAfterMissForTest(std::function<void(std::function<void()> go)> hold);
  /**
   * Tests: this host's LAN IPv4 addresses, as the registration of a peer's listen addresses reads them (the LAN
   * address kept beside a record, docs/PEER_REACH.md § 4.4), in place of its interfaces'; none (nullopt) reads the
   * interfaces again. Any thread.
   */
  void SetLanIpv4HostsForTest(std::optional<std::vector<std::string>> hosts);
  /**
   * Remember the relays `peer_id` names (a directory row's endpoint, a node's link: mesh-types RelayNames.h), kept as
   * NamedRelays keeps them; none forgets them. A mesh port's open to the peer tries them after the peer's addresses,
   * and before a DHT lookup (home-reach HR005). A DHT lookup registers what the peer's record names itself. Any thread.
   */
  void RegisterPeerRelays(const std::string& peer_id, const std::vector<std::string>& relays);
  /** On the lane: the relays known for `peer_id`, best first; none: empty. */
  std::vector<std::string> PeerRelaysOnLane(const std::string& peer_id) const;
  /** LAN-confirmed: a connected Amp link (mDNS / LAN dial). */
  bool PeerLanConfirmed(const std::string& peer_id) const;

  // --- reach --------------------------------------------------------------------------------
  CircuitReachRoe TryEnsureCircuitHopReachable(const std::string& hop_peer_id);
  CircuitReachRoe TryEnsurePeerReachable(const std::string& peer_key);
  /**
   * `on_done` once: on the reach's thread, at once on the caller when the mesh cannot reach (stopping, no circuit reach,
   * no peer), or Unavailable inside the edge that invalidates the wiring while it is pending (v12.0.1: never dropped).
   */
  void TryEnsurePeerReachableAsync(const std::string& peer_key, CircuitReachDone on_done);
  /** Rendezvous relays: dial surface for reach, parking so this node is reachable (stable object). */
  CircuitRendezvousCoordinator& Rendezvous() { return rendezvous_; }
  /**
   * What the mesh has seen of reaching each peer (docs/PEER_REACH.md § 4), fed by the wired Amp
   * stack's link events. Stable object; readable from any thread.
   */
  const PeerReachRecord& ReachRecord() const { return *reach_record_; }
  /** The record as of the mesh's current network (a Down mark from before a network change reads Unknown). */
  uint64_t NetworkGeneration() const;
  /** What the record says about `peer_id` on the current network. Any thread. */
  PeerReachFacts ReachFacts(const std::string& peer_id) const;
  /**
   * Peers for a job the app drives — directory queries, DHT lookups (docs/PEER_REACH.md § 5):
   * `candidates` in the app's order; those with a link up first, then the record's latest
   * successes, then the rest; none the record holds down; at most `max`. Any thread.
   */
  std::vector<std::string> ChoosePeers(const std::vector<std::string>& candidates, size_t max) const;

private:
  friend class MeshPort; // WatchDialMiss: the port's, not API

  /**
   * `on_missed` once, on the io lane, when a dial to `peer_id` fails at a proved address (PEER_REACH.md § 4.2a: one the
   * record takes, or one it does not take only because nobody outside was heard; not a carried or yielding dial), or
   * once a failed dial is closed at an address the record the DHT holds for the peer names, proved or not (its
   * PeerReachFacts::dial_tried), while the returned token lives. A port's open watches its peer while its reach runs:
   * the lookup after a miss starts then, beside the reach (docs/DHT.md § 4.4). Any thread.
   */
  std::shared_ptr<void> WatchDialMiss(const std::string& peer_id, std::function<void()> on_missed);
  MeshHost* mesh() const { return deps_.mesh ? deps_.mesh() : nullptr; }
  std::shared_ptr<pp::SerialExecutor> StateLane() const;
  void SetStateLane(std::shared_ptr<pp::SerialExecutor> lane);
  /** Debug assertions: on the state lane (unwired: anywhere, an edge holds the edge lock). */
  bool OnStateLane() const;
  /** `task` where the state lives: posted to the lane; unwired, now on the caller (as an edge). */
  void Post(std::function<void()> task);
  /**
   * A record the DHT found or holds: its addresses registered as RegisterPeerListenMultiaddrs does, but unproved (the
   * DHT's word proves no address; docs/DHT.md § 6), with the address the peer is dialled at kept when that one is on
   * this host's LAN and the record names no address there. When `cut` reads true as the registration runs (a newer
   * record than the one registered last, NewerThanRegisteredOnLane), a direct dial to the peer under way at an address
   * the record does not name is cut (IDialRegistry::CutDialNotNamed; docs/PEER_REACH.md § 4.4).
   */
  void RegisterFoundListenMultiaddrs(const std::string& peer_id, const std::vector<std::string>& multiaddrs,
                                     std::function<void(const std::string& peer_id)> on_registered,
                                     std::shared_ptr<const bool> cut = nullptr);
  void RegisterListenMultiaddrs(const std::string& key, const std::vector<std::string>& multiaddrs,
                                pp::amp::AddressProof proof, std::function<void(const std::string& peer_id)> done,
                                std::shared_ptr<const bool> cut = nullptr);
  /** `book_changed`, when given, is set when the listen book changed (PublishListenBook is then due). */
  std::string RegisterPeerListenMultiaddrsOnLane(const std::string& key, const std::vector<std::string>& multiaddrs,
                                                 pp::amp::AddressProof proof, bool cut = false,
                                                 bool* book_changed = nullptr);
  /** The book's entry for `key` with `said` (best first) as its newest; true when it changed. Owner. */
  bool NoteSaidOnLane(const std::string& key, const std::vector<std::string>& said);
  void RefreshLocalViewOnLane();
  /**
   * HR004: a serving host the climb found no public way to keeps parked on relays (a park now and then, renewing its
   * leases), and its reachability hears where it is parked — the relayed rung. On the local view's refresh.
   */
  void KeepHomeParkedOnLane(MeshHost& m, const std::vector<std::string>& parked);
  void PublishLocalView(MeshLocalView view);
  /** Refresh the local view periodically while wired (the mesh's addrs change without notice). */
  void ArmLocalViewRefresh();
  void PublishListenBook();
  /** Answer every callback still pending with its "the wiring went" answer (edges only). */
  void AnswerPending();
  void WireDialRegistry(MeshHost* m, const MeshIoContext& io);
  void WireCircuitHopReach(MeshHost* m, const MeshIoContext& io);
  /** Feed the record from `m`'s Amp link events (once per Amp stack). */
  void WireReachRecord(MeshHost* m);
  /**
   * In an edge, before the objects the ports reach through (dial registry, circuit reach, the mesh)
   * are replaced or stopped: detach every port made so far (on the lane while there is one). Returns them, for a
   * caller that then waits for their reads (InvalidateAsyncOps).
   */
  std::vector<std::shared_ptr<MeshPort>> DetachPorts();
  /**
   * InvalidateAsyncOps' edge (Clear's too): in an edge, on the lane while there is one. Returns the ports it detached,
   * for its caller to drain once the edge is done.
   */
  std::vector<std::shared_ptr<MeshPort>> InvalidateOnEdge();
  /**
   * After the edge that detached `ports`, on the caller, never the lane: wait for their reads still in flight
   * (MeshPort's read gate). Every edge that detaches a mesh's ports before that mesh can stop ends with it.
   */
  static void DrainReads(const std::vector<std::shared_ptr<MeshPort>>& ports);

  MeshConnectivityDeps deps_;
  std::function<void(const std::string&)> on_relay_chosen_;
  std::function<void(const std::string&)> on_relay_parked_;
  ListenBook peer_listen_mas_; // state lane
  /** Each key's last registration, by a count that only grows (state lane): the oldest leaves a full book first. */
  std::unordered_map<std::string, uint64_t> listen_book_registered_;
  uint64_t listen_book_registrations_ = 0; // state lane
  /** The relays peers name, by PeerId (state lane); at most kMaxPeerRelaysBook peers. */
  std::unordered_map<std::string, std::vector<std::string>> peer_relays_;
  static constexpr size_t kMaxPeerRelaysBook = 4096;
  /** Which of a peer's DHT records: its `seq` and its issue time (`issued_at`). */
  struct RegisteredRecord {
    int64_t seq = 0;
    int64_t issued_at = 0;
    bool operator==(const RegisteredRecord&) const = default;
  };
  /**
   * The DHT record a lookup's answer registered last for each peer (state lane); at most kMaxPeerRelaysBook peers,
   * emptied when full. A lookup after a miss looks past the record held only when it is this one: any other (a lower
   * or a higher `seq`, or the same `seq` issued at another time) was not what the reach failed at, so it is registered
   * first (docs/DHT.md § 4.4).
   */
  std::unordered_map<std::string, RegisteredRecord> dht_registered_;
  void NoteDhtRegisteredOnLane(const std::string& peer_id, RegisteredRecord record);
  bool DhtRegisteredOnLane(const std::string& peer_id, RegisteredRecord record) const;
  /** `record` is newer than the one registered last for the peer (a higher `seq`), or none is registered. */
  bool NewerThanRegisteredOnLane(const std::string& peer_id, RegisteredRecord record) const;
  void RegisterPeerRelaysOnLane(const std::string& peer_id, const std::vector<std::string>& relays);
  /**
   * On the lane: `run` once the peer's failed dial is closed (PeerReachRecord::DialClosing: its last attempt told), or
   * at once when none is closing; at most 200 ms after `waited_from_ms`, then without it (logged).
   */
  void RunOnceDialClosed(const std::string& peer_id, std::function<void()> run, int64_t waited_from_ms);
  /** LookUpPeerFound and LookUpPeerAfterMiss. */
  void LookUpPeerIn(const std::string& peer_id, bool after_miss, std::optional<ReachTried> tried,
                    std::function<void(PeerLookUp)> done);
  void LookUpAfterMissHeld(const std::string& peer_id, std::optional<ReachTried> tried,
                           std::function<void(PeerLookUp)> done);
  /** The record held has no way here: held down (AmpDhtProtocol::NoWayHere), or, with `tried`, tried by the reach. */
  bool NoWayHereOnLane(const AmpDhtProtocol& dht, const PeerRoutingRecord& held,
                       const std::optional<ReachTried>& tried) const;
  mutable std::mutex listen_book_mu_;
  std::shared_ptr<const ListenBook> listen_book_ = std::make_shared<const ListenBook>();
  mutable std::mutex hop_policy_mu_;
  std::shared_ptr<const MeshHopPolicy> hop_policy_ = std::make_shared<const MeshHopPolicy>();
  uint64_t local_view_timer_ = 0; // state lane
  bool wired_ = false;            // state lane: between Wire and InvalidateAsyncOps
  /** KeepHomeParkedOnLane (state lane): the last park asked, and whether one was since the host wanted parking. */
  std::chrono::steady_clock::time_point home_parked_at_{};
  bool home_park_asked_ = false;
  /**
   * Serializes edges (they nest: Clear and Wire hold it around RunEdge). Never taken on the lane, so an edge may wait
   * on the caller while holding it (the ports' reads drain: DrainReads).
   */
  std::recursive_mutex edge_mu_;
  /** Guards `lane_` only: a leaf, never held while running anything. */
  mutable std::mutex lane_mu_;
  /** The wired mesh's io lane: where the state lives (null: unwired). */
  std::shared_ptr<pp::SerialExecutor> lane_;
  mutable std::mutex local_view_mu_;
  std::shared_ptr<const MeshLocalView> local_view_ = std::make_shared<const MeshLocalView>();
  std::unique_ptr<PeerSessionDialRegistry> dial_registry_;
  std::unique_ptr<ICircuitHopReach> circuit_hop_reach_;
  std::shared_ptr<pp::Executor> work_; // set at Wire, read at consumers' bind points like Dial()
  std::shared_ptr<pp::SerialExecutor> test_lane_;
  IDialRegistry* test_dial_ = nullptr;
  ICircuitHopReach* test_circuit_reach_ = nullptr;
  mutable std::mutex test_hold_mu_;
  std::function<void(std::function<void()> go)> test_after_miss_hold_; // test_hold_mu_
  std::optional<std::vector<std::string>> test_lan_ipv4_hosts_;        // test_hold_mu_
  /** Shared with the link listener, which lives as long as the Amp stack it was added to. */
  std::shared_ptr<PeerReachRecord> reach_record_ = std::make_shared<PeerReachRecord>();
  /** WatchDialMiss's watchers by peer; the reach record's listener holds it too (it outlives this). */
  struct DialMissWatchers {
    std::mutex mu;
    std::unordered_multimap<std::string, std::weak_ptr<std::function<void()>>> by_peer; // mu
    /** The live watchers of `peer_id`, taken out: each is told once. */
    std::vector<std::shared_ptr<std::function<void()>>> Take(const std::string& peer_id);
  };
  std::shared_ptr<DialMissWatchers> dial_miss_watchers_ = std::make_shared<DialMissWatchers>();
  const void* reach_record_amp_ = nullptr; // the Amp stack already feeding it (edges only)
  PunchIntroducerWalk punch_;
  CircuitRendezvousCoordinator rendezvous_;
  /** The ports made for the current wiring (edges only): detached by the next rewire or stop. */
  std::vector<std::weak_ptr<MeshPort>> ports_;
  pp::Lifetime deferred_;
  pp::Lifetime objects_;
  /**
   * The callbacks Post()ed work answers, not answered yet: a wiring's edge (InvalidateAsyncOps, ResetAfterMeshStop,
   * Clear, a rewire) answers each still pending (AnswerPending), so none is dropped with its post (v12.0.1).
   */
  PendingDones<std::function<void(PeerLookUp)>> lookups_;               // not known: no address learned
  PendingDones<std::function<void(Roe<void>)>> punches_;                // an error: the mesh stopped
  PendingDones<std::function<void(const std::string&)>> registrations_; // "": nothing dialable registered
  PendingDones<CircuitReachDone> reaches_;                              // Unavailable: the mesh stopped
  /**
   * Everything Post()ed: the destructor drops what is queued and waits for one running, and is its end
   * (Lifetime::CloseAndWait): nothing posted from then on runs, what a task running then posts included.
   */
  pp::Lifetime self_;
};

} // namespace pp::mesh
