#pragma once

#include "mesh/l4/circuit/CircuitBridgeTarget.h"
#include "mesh/reach/MeshReachPorts.h"

#include "common/CodedFailure.h"
#include "common/Module.h"
#include "common/SerialExecutor.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
namespace pp::mesh {

/** Kind of mesh link a reach settled on. */
enum class PeerLinkKind : uint8_t {
  Unknown = 0,
  /** ADP association from a plain dial. */
  Direct,
  /** ADP association opened by a punch. */
  Punched,
  /** Nested link over a relay circuit carrier (or a carrier-only link). */
  Relayed,
};

const char* PeerLinkKindName(PeerLinkKind kind);

/**
 * How this side takes part in establishing the link.
 *
 * - **Reach**: this side wants the link — dial, then build a relay circuit, then punch.
 * - **Await**: the peer is reaching this side (an out-of-band agreement says so). Keep the relay
 *   link that makes us reachable intact (no speculative private dials), punch toward the peer, no
 *   circuit of our own, and wait longer for the peer's link to land.
 *
 * Await is only valid when the peer is known to Reach; this class does not negotiate roles.
 *
 * - **ExistingLinkOnly** (v12): a link that is up, or nothing — never dial, punch or build a circuit. Settles at once on
 *   a Connected link under any of the keys (reused); else fails NoEndpoint. The address-disclosure gate: a peer
 *   outside the audience is opened only on an existing link, never reached (reaching it would disclose this node's
 *   address). It ignores the knobs for building a path (exclude_direct, fresh_link, allow_punch, the standby priority,
 *   the advertised relays, the await hold, race_circuit).
 */
enum class PeerReachMode : uint8_t {
  Reach = 0,
  Await,
  ExistingLinkOnly,
};

struct PeerReachRequest {
  /**
   * Dial keys the mesh may know this peer under; `keys[0]` is primary (dial / circuit target).
   * Extra keys are aliases that only count toward "already connected / dialable".
   */
  std::vector<std::string> keys;
  PeerReachMode mode = PeerReachMode::Reach;
  /** Previous direct link was unusable (e.g. one-way media) — insist on a relayed link. */
  bool exclude_direct = false;
  /** Previous "connected" link was stale — drop it and redial. */
  bool fresh_link = false;
  /**
   * Await may punch toward the peer (call-path policy). False: wait for the peer's circuit
   * only — a mobile pair anchors on the relay, and a punched path dies with the next rebind.
   * Reach still punches after a circuit miss (a last resort, whatever the policy).
   */
  bool allow_punch = true;
  /** exclude_direct for a call's standby: the relay may refuse it for load, lowest first. */
  CircuitStandbyPriority circuit_standby_priority = CircuitStandbyPriority::None;
  /**
   * Reach: the relays the peer says it holds reservations on (a call's accept, H013), best
   * first. The circuit tries them before its own ranking; only they earn a same-relay retry.
   */
  std::vector<std::string> advertised_relays;
  /**
   * Reach: a relay the circuit tries after the other relays of its band (the advertised ones, then the rest), as the
   * walk orders them; empty: none. The last move of the walk's order: it never drops the relay (docs/DHT.md § 8.4 —
   * the DHT helper that found the peer, under MeshHelperAsCarrier::Lower).
   */
  std::string relay_last_in_band;
  /**
   * Await: keep waiting for the peer's circuit at least this long from the start (a call's answerer
   * waits for the caller, whose call accept may still be crossing a slow inbox — H013). The waiter
   * ends it sooner by cancelling. 0: the usual dial-overlap budget.
   */
  int64_t await_hold_ms = 0;
  /**
   * Reach: build the relay circuit at once, beside the direct dial, instead of after the dial budget
   * (12 s), and settle on whichever link connects first — for a pair whose relay is the anchor anyway
   * (a call with a mobile end): a peer the dial cannot reach then costs the circuit's time, not 12 s and then the
   * circuit. The dial goes on (redials within its budget) while the circuit builds; a direct link that lands first
   * settles the reach Direct, as without the race. The racing circuit does not punch: the punch, the last resort, waits
   * until the dial is done; once the punch has ended, the dial redials until the reach's deadline. Only a dial to a
   * public Preferred is raced — a private one is still parked for first and skipped once parked (H010; the circuit
   * then starts at once anyway). Ignored by Await and exclude_direct (no direct dial to race). docs/PEER_REACH.md § 5.
   */
  bool race_circuit = false;
  /**
   * Whom the reach is for (PeerReachRole, the caller's word). Peer: outside the host's direct-connections audience
   * (MeshHost::SetAddressDisclosure) the reach starts nothing direct, whatever the mode: no dial, no LAN dial, no
   * punch, no race; a circuit only, settled Relayed. ThirdParty (a relay, store, node, seed or hop): as any reach.
   */
  PeerReachRole role = PeerReachRole::Peer;
};

struct PeerReachResult {
  PeerLinkKind kind = PeerLinkKind::Unknown;
  /** Settled immediately on a link that was already Connected (no dial this time). */
  bool reused_link = false;
};

using PeerReachId = uint64_t;

/**
 * What a reach dials through, and the lane it runs on: the mesh's io lane (`MeshConnectivity::Lane`;
 * docs/THREADING.md), or a test's. Null lane: no mesh — every reach fails at once.
 */
struct PeerReachPorts {
  IDialRegistry* dial = nullptr;
  ICircuitHopReach* circuit = nullptr;
  std::shared_ptr<pp::SerialExecutor> lane;
  /**
   * This node's listen multiaddrs, read on the lane. A peer whose private Preferred sits on one of
   * their /24s is dialed once, briefly, before the seed park (docs/PEER_REACH.md § 5). None: never.
   */
  std::function<std::vector<std::string>()> local_listen_addrs;
  /**
   * The lane's clock, in ms: what the reach's deadlines are measured on (its timers run on the lane).
   * None: the wall clock. A test with a ManualExecutor lane passes that executor's clock.
   */
  std::function<int64_t()> now_ms;
};

/**
 * Establishes a mesh link to one peer: direct dial (ADP EnsureAssociation), relay circuit and
 * punch (ICircuitHopReach), gated on a Connected bootstrap seed park. Knows nothing about what
 * the link will carry.
 *
 * Threading: all reach state lives on its lane (the mesh's io lane), steps and timers included —
 * so link state is read where it changes. `on_done` runs at most once — on the lane, or inline on
 * the thread that calls Ensure without a lane, Cancel / CancelAll, or SetDeps with another lane
 * (the attempts fail: their steps were on the old one); callers hop to their own owner.
 * Destruction drops pending callbacks without running them.
 */
class PeerReachCoordinator : public Module {
public:
  /**
   * Why a reach failed: the most telling failure of the attempt — the direct dial's when that
   * failed last, the circuit's when that ran last (docs/ERRORS.md).
   */
  enum class Err : int32_t {
    Ok = 0,
    /** No mesh: no lane, no dial registry, or the mesh stopped. */
    Unavailable,
    /** No peer key. */
    BadRequest,
    Cancelled,
    NoEndpoint,
    DialInBackoff,
    /** Too many dials or links. */
    DialBusy,
    NoAnswer,
    /** The handshake failed. */
    Refused,
    /** The OS could not send: the link may be stale (dial fresh next time). */
    TransportFailed,
    /** The circuit / punch step failed (`message` has its chain). */
    CircuitFailed,
    /** The budget ran out without a link and without a more specific failure. */
    NotConnected,
    /**
     * The peer answered the dial in another wire or MSH version: it needs an update, or this side does
     * (`message` says which). Not re-dialed within the attempt — the answer would be the same.
     */
    VersionMismatch,
    Generic,
    /**
     * The peer is outside the host's direct-connections audience (MeshHost::SetAddressDisclosure): a direct upgrade
     * is refused, or a dial it was not to start (DialErr::OutsideAudience); the relayed link stays (relay only).
     */
    OutsideAudience,
  };
  using Failure = CodedFailure<Err>;
  using ReachRoe = CodedRoe<PeerReachResult, Err>;
  using UpgradeRoe = CodedRoe<void, Err>;
  using SeedParkAwait = std::function<void(std::function<void(bool parked)>, int timeout_ms)>;
  using Done = std::function<void(ReachRoe)>;
  /** What a reach's dials found, told beside its answer (Ensure with a DoneSeeing). */
  struct DialsSeen {
    /**
     * A dial was due and the dial book had no key for it: no key of the peer's was in the book when the reach was to
     * dial, or its dial was answered DialErr::EndpointNotRegistered. That answer also ends a dial that had started and
     * was waiting on its host name's address when the key left the book; it reads the same here, and costs at most
     * one more registration and dial of the record held, in that open. False once any dial of the reach was answered
     * any other way, or is still out when the reach ends.
     */
    bool none_booked = false;
  };
  using DoneSeeing = std::function<void(ReachRoe, DialsSeen)>;

  /** A direct dial's failure, as the reach's. */
  static Failure WrapLinkFailure(const DialFailure& link);
  /** The circuit / punch step's failure, as the reach's. */
  static Failure WrapCircuitFailure(const CircuitReachFailure& circuit);

  explicit PeerReachCoordinator(PeerReachPorts ports);
  ~PeerReachCoordinator() override;

  PeerReachCoordinator(const PeerReachCoordinator&) = delete;
  PeerReachCoordinator& operator=(const PeerReachCoordinator&) = delete;

  /**
   * Rewire mesh ports (listen sync). On the same lane, in-flight reaches pick up the new pointers on
   * their next step; on another lane (mesh stopped / restarted) they fail with "mesh stopped".
   */
  void SetDeps(PeerReachPorts ports);
  /** Await at least one bootstrap seed Connected before circuit / punch (H010). */
  void SetSeedParkAwait(SeedParkAwait park);
  /** Shrink the direct-dial budget for gtests (<= 0 = production default). */
  void SetDialBudgetMsForTest(int budget_ms);

  PeerReachId Ensure(PeerReachRequest request, Done on_done);
  /** Ensure, told beside its answer what its dials found. */
  PeerReachId Ensure(PeerReachRequest request, DoneSeeing on_done);
  /**
   * Abort any in-flight dial to `key` and clear its backoff, so the channel open (or the next
   * reach) starts from a clean dial state. Does not touch a Connected link.
   */
  void AbandonDial(const std::string& key);

  // --- Link-state operations for owners. UI thread (as the owners' callers were before). ---

  /** Mesh ports are bound (a dial registry exists). */
  bool Available() const;
  /** A relay circuit path is available (circuit / punch reach wired). */
  bool HasCircuitReach() const;
  /** A relay circuit hop is registered for `key` (the link rides a relay). */
  bool HasRelayHop(const std::string& key) const;
  /**
   * Forget the path state for `key` — relay hop registration and dial backoff — so the next
   * reach re-selects a path from scratch (e.g. after one-way media on the current one).
   */
  void ForgetPath(const std::string& key);
  /** The owner no longer needs a link to `key`: abort its in-flight dial, drop its relay hop. */
  void ReleasePeer(const std::string& key);
  /**
   * Abort in-flight circuit / punch attempts (StartBridge etc.). Circuit reach is shared, so this
   * aborts every pending attempt, not just this owner's — callers use it on failure / teardown.
   */
  void AbortCircuitAttempts();
  /**
   * During a relayed call: punch toward `peer_id` with the circuit's relay as introducer. OK once a direct link is
   * Connected — the call moves onto it by itself. `on_done` on the lane (inline when there is none). `peer_id` is a
   * Peer (PeerReachRole): one outside the host's direct-connections audience is refused (OutsideAudience).
   */
  void UpgradeToDirect(const std::string& peer_id, std::function<void(UpgradeRoe)> on_done);
  /**
   * Pick the dial key for a peer known under both an alias (e.g. `account:`) and its mesh PeerId.
   * The PeerId is preferred: the Connected PeerLink lives under it, while the alias can look
   * dialable through a stale entry (dogfooding: AssociationNotReady forever). When only the
   * alias is dialable, its Preferred multiaddr is copied onto the PeerId. Returns the alias only
   * when the alias is dialable and the PeerId still is not (no Preferred to copy).
   */
  std::string PreferDialKey(const std::string& alias, const std::string& peer_id);
  /** Completes the reach with an error (inline) and drops its pending steps. */
  void Cancel(PeerReachId id);
  void CancelAll();

private:
  struct Attempt;
  using AttemptPtr = std::shared_ptr<Attempt>;

  std::shared_ptr<pp::SerialExecutor> Lane() const;
  /** On the lane (or there is none). Debug assertions. */
  bool OnLane() const;
  void FailAll(const Failure& failure);
  void Start(const AttemptPtr& a);
  void Tick(const AttemptPtr& a);
  void ScheduleTick(const AttemptPtr& a, int delay_ms);
  void Finish(const AttemptPtr& a, ReachRoe result);
  /** Finish told `seen` (off the lane: a cancel, the mesh stopped, where its dials are not read). */
  void Finish(const AttemptPtr& a, ReachRoe result, DialsSeen seen);
  bool TrySettleConnected(const AttemptPtr& a);
  /** An await's hold (PeerReachRequest::await_hold_ms); 0 for a reach. */
  static int64_t AwaitHoldMs(const Attempt& a);
  bool MaybeParkBeforePrivateDial(const AttemptPtr& a);
  bool MaybeDialOnOurLan(const AttemptPtr& a);
  void OnLanDialDone(const AttemptPtr& a, bool ok, bool connected_now, bool direct_now);
  bool MaybeStartAssociation(const AttemptPtr& a);
  /** ExistingLinkOnly: settle on a Connected link, else fail (no path of its own). */
  void StartExistingLinkOnly(const AttemptPtr& a);
  void OnAssociationDone(const AttemptPtr& a, DialRoe assoc, bool connected_now, bool direct_now);
  /** What a circuit / punch step does (KickCircuit). */
  enum class CircuitStep : uint8_t {
    /** A circuit, then a punch when it misses (a reach after its dial). */
    CircuitThenPunch,
    /** A punch only (an await; its path policy may turn it off). */
    PunchOnly,
    /** A circuit only, beside the dial (race_circuit). */
    RaceCircuit,
    /** The punch after a raced circuit missed, once the dial is done (always: the last resort). */
    PunchAfterRace,
  };
  bool MaybeStartCircuit(const AttemptPtr& a);
  /** Mark the circuit started, cover it in the deadline, then park on a seed and kick `step`. */
  void BeginCircuit(const AttemptPtr& a, CircuitStep step);
  void KickCircuit(const AttemptPtr& a, CircuitStep step);
  /** race_circuit: the dial just started — start the circuit beside it. */
  bool MaybeRaceCircuit(const AttemptPtr& a);
  /** While a raced circuit or dial is out: redial within the dial budget, or punch once both missed. */
  bool MaybeRaceStep(const AttemptPtr& a);
  bool MaybePunchAfterRace(const AttemptPtr& a);
  /** A raced circuit's punch waits for the dial until here: the dial budget's end. */
  static int64_t PunchMayStartMs(const Attempt& a);
  /** A raced circuit's punch has run and ended. */
  static bool RacePunchDone(const Attempt& a);
  /**
   * The dial's own redials stop here: the reach deadline, except for a raced circuit until its punch is done (the
   * dial budget's end, so the punch never shares the peer's path with a redial).
   */
  static int64_t RedialUntilMs(const Attempt& a);
  /** The dial's next attempt, after the redial backoff (kAssocRedialBackoffMs). */
  void ScheduleRedial(const AttemptPtr& a);
  int64_t NowMs() const;
  void OnCircuitDone(const AttemptPtr& a, CircuitReachRoe via, bool connected_now, bool relayed_now);

  bool AnyConnected(const Attempt& a) const;
  bool AnyConnectedDirect(const Attempt& a) const;
  bool AnyConnectedPunched(const Attempt& a) const;
  bool AnyDialable(const Attempt& a) const;
  bool AnyCircuitHop(const Attempt& a) const;
  bool AnyConnectedRelayed(const Attempt& a) const;
  bool PreferredIsPublic(const Attempt& a) const;
  /** The private IPv4 Preferred shares a /24 with one of this node's listen addrs. */
  bool PreferredOnOurLan(const Attempt& a) const;
  void ClearBackoff(const Attempt& a);

  std::atomic<IDialRegistry*> dial_{nullptr};
  std::atomic<ICircuitHopReach*> circuit_{nullptr};
  mutable std::mutex mu_;                                        // a leaf: never held while posting or calling out
  std::shared_ptr<pp::SerialExecutor> lane_;                     // mu_
  std::function<std::vector<std::string>()> local_listen_addrs_; // mu_
  std::function<int64_t()> now_ms_;                              // mu_
  SeedParkAwait seed_park_;
  int64_t dial_budget_ms_;
  PeerReachId next_id_ = 1;
  std::unordered_map<PeerReachId, AttemptPtr> attempts_;
  /** Guards `this` in deferred steps; bumped on destruction. */
  std::shared_ptr<std::atomic<bool>> alive_;
};

} // namespace pp::mesh
