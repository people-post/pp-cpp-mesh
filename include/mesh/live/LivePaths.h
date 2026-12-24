#pragma once

#include "amp/L1/Clock.h"
#include "amp/link/AmpGuest.h"
#include "amp/link/AmpRuntime.h"
#include "common/CodedFailure.h"
#include "mesh/host/AmpLinkConfig.h"
#include "mesh/live/LivePathLogic.h"
#include "mesh/live/LivePathPort.h"
#include "mesh/reach/PeerReachCoordinator.h"
#include "mesh/shared/LaneFramePoster.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {

class MeshConnectivity;
class LivePaths;
/** The service's state (LivePaths.cpp): a set's handle holds it weakly. */
struct LivePathsImpl;

/** Why a live-paths call failed: the port's open codes, then the paths' own. Local only. */
enum class LivePathErr : int32_t {
  Ok = 0,
  /** The service is stopped (or was never wired). */
  NotStarted,
  /** No peer, no tag, or a call on the wrong kind of set. */
  BadRequest,
  // The port's open (pp::amp::PortOpenErr, the same meaning).
  NoAddress,
  Busy,
  Unreachable,
  HandshakeFailed,
  VersionMismatch,
  Refused,
  RefusedNoHandler,
  LinkGone,
  Timeout,
  // The paths'.
  /** A move to the link the set already rides: nothing to move. */
  AlreadyOnLink,
  /** A migration or standby add is under way. */
  InProgress,
  /** The set has no live path to move (not ready yet, or reconnecting for a standby). */
  NotReady,
  /** The set has a standby already (one per set). */
  StandbyPresent,
  /** The peer answered the migration or standby add no. */
  PeerRefused,
  /** The link is direct or punched and the set is relay-only. */
  RelayOnly,
  /** The set was closed, or the channel ended before the step finished. */
  Closed,
};
using LivePathFailure = pp::CodedFailure<LivePathErr>;
using LivePathRoe = pp::CodedRoe<void, LivePathErr>;
using LivePathDone = std::function<void(LivePathRoe)>;
const char* LivePathErrName(LivePathErr err);

/** A path to take: how to reach the peer (the reach's knobs) and whether the path must be relayed. */
struct LivePathSpec {
  /** Its keys add aliases to the set's peer; mode, fresh_link, race_circuit, standby priority, relays as the reach's. */
  PeerReachRequest reach;
  /** Never a direct or punched link (so the peer never learns our address): the reach is asked with exclude_direct,
   *  and a link that is not relayed is refused. A set opened relay-only stays so for every path it takes. */
  bool relay_only = false;
};

/** What the caller (the call) says about a set: its tag, its role, and its windows. */
struct LivePathSetOptions {
  /** The call's id: what `migrate` / `path_add` carry, and how the peer's new paths find this set. */
  std::string tag;
  /** This side offered the call: the migration glare winner and quiet rebind's driver (offerer, then PeerId). */
  bool offerer = false;
  /** The peer's role as its own messages said (a dual dial can make both offerers); unset: the other role. */
  std::optional<bool> remote_offerer;
  /** The call's media key epoch, carried in `migrate` / `path_add` and checked against the peer's. */
  uint32_t media_epoch = 0;
  /** Every path relayed (LivePathSpec::relay_only, for the set's whole life: rebinds and upgrades included). */
  bool relay_only = false;
  /**
   * How long a set that lost its last path waits for a new one before it is gone. Unset: the service's limits'
   * (MeshLimits::reconnect_window, v12).
   */
  std::optional<std::chrono::milliseconds> reconnect_window;
};

/** Why a set is gone (`on_paths_gone`). */
enum class LivePathsGone : uint8_t {
  /** Not ready within its deadline (the Open's `within`; an inbound set's 15 s). */
  Timeout,
  /** Its link went before it was ready. */
  LinkLost,
  /** The peer closed or reset its control channel before it was ready. */
  ClosedByPeer,
  /** A channel ended before it was ready (this side, or the link). */
  Closed,
  /** It was ready, lost its last path and no new one came within the reconnect window: a dropped call. */
  ReconnectWindow,
};
const char* LivePathsGoneName(LivePathsGone why);

/** A media frame received, as it came (its clear header read for the de-dupe), with the path it came on. */
struct LiveMediaFrame {
  std::vector<uint8_t> frame;
  uint8_t channel = 0;
  uint32_t seq = 0;
  uint32_t path_gen = 0;
  PeerLinkKind kind = PeerLinkKind::Unknown;
};

/**
 * What a set tells its caller, on the Amp lane, never under the service's lock: the caller may call the set or
 * the service back from inside them (but not `LivePaths::Stop`).
 */
struct LivePathEvents {
  /** The active path has control and media (an outbound set's `OpenMedia`; an inbound one's media, once accepted). */
  std::function<void()> on_ready;
  /** A control message that is no path message (the call's own: hello, hello_ack, bye, …), as it came. */
  std::function<void(const std::vector<uint8_t>& message)> on_control;
  /** A media frame on any of the set's paths, once (de-duped by channel and seq across paths). */
  std::function<void(const LiveMediaFrame& frame)> on_media;
  /** Media is sent on another path now (a migration, failover, fall back or rebind): its kind and generation. */
  std::function<void(PeerLinkKind kind, uint32_t gen)> on_path_changed;
  /** The set lost its last path; it waits the reconnect window for a new one (a MigrateTo brings it back). */
  std::function<void()> on_path_lost;
  /** The set is gone, by itself (never for the caller's Close, nor for a failure a done callback reports). */
  std::function<void(LivePathsGone why)> on_paths_gone;
  /** A direct (or punched) link to the peer came up while the set rides a relay (never for a relay-only set). */
  std::function<void(pp::amp::LinkHandle link, PeerLinkKind kind)> on_direct_available;
};

/** A set's paths now (any thread). */
struct LivePathState {
  enum class Phase : uint8_t {
    /** Reaching the peer and opening control. */
    Opening,
    /** Control is up; media not yet (or not accepted yet, inbound). */
    Control,
    Ready,
    /** Closed or gone. */
    Closed,
  };
  Phase phase = Phase::Closed;
  std::string peer_id;
  std::string tag;
  bool inbound = false;
  bool accepted = false;
  bool relay_only = false;
  PeerLinkKind active_kind = PeerLinkKind::Unknown;
  uint32_t active_gen = 0;
  pp::amp::LinkHandle active_link{};
  /** A migration's or standby add's path is being brought up. */
  bool candidate = false;
  bool standby = false;
  PeerLinkKind standby_kind = PeerLinkKind::Unknown;
  /** No path; waiting the reconnect window. */
  bool reconnecting = false;
  /** The previous path drains after a switch. */
  bool retiring = false;
};

/** The reliable figures of the link the active path rides (what Amp's lane last published). */
struct LivePathCounters {
  bool available = false;
  uint64_t link_id = 0;
  uint64_t reliable_sent = 0;
  uint64_t retransmits = 0;
  int64_t srtt_ms = -1;
};

/**
 * One call's paths (a handle; `LivePaths` holds the set). Mutating calls may come from any thread: they post to the
 * Amp lane and run there in the order posted; their `done` runs on the lane. `Send`, `State` and `Counters` answer at
 * once. A handle outlives its set safely (calls then do nothing, or answer Closed; NotStarted once the service is
 * stopped). Each `done` is answered exactly once, never dropped.
 */
class LivePathSet {
public:
  uint64_t Id() const { return id_; }

  /**
   * Inbound: take the set (the caller's session handshake admitted it): its tag, role and events. Control messages
   * that came before are delivered now, in order. A set never accepted goes after 15 s (`on_paths_gone` is not told:
   * it had no events).
   */
  void Accept(LivePathSetOptions options, LivePathEvents events);
  /**
   * Outbound: open the media channel on the active path's link. When is the caller's: after its session handshake
   * (the call layer opened media after `hello_ack`; an older peer drops a media channel that comes first). `done`
   * once; ready follows. A failure closes the set (no `on_paths_gone`: `done` says it).
   */
  void OpenMedia(LivePathDone done);

  /**
   * Reach the peer as `spec` says and keep that path as the set's warm standby (`path_add`: the migration's
   * handshake; TX stays where it is). One standby per set. `within` bounds the reach and the channel's open; the
   * handshake then has the migrate timeout.
   */
  void AddStandby(LivePathSpec spec, std::chrono::milliseconds within, LivePathDone done);
  /**
   * Make-before-break: reach the peer as `spec` says and move media onto that path (`migrate`); the old path drains
   * and is released (and kept as the standby). `done` is OK once media flows there; else why the set stayed:
   * AlreadyOnLink, InProgress, PeerRefused (the peer's glare win: its own migration goes ahead), Timeout, Closed, ….
   */
  void MigrateTo(LivePathSpec spec, std::chrono::milliseconds within, LivePathDone done);
  /** The same onto the one Connected link `link` names (no reach). */
  void MigrateTo(pp::amp::LinkHandle link, LivePathDone done);
  /** The same as a standby, on `link`. */
  void AddStandby(pp::amp::LinkHandle link, LivePathDone done);
  /**
   * While the set rides a relay, move it onto a direct (or punched) link to the peer as soon as one is up (the
   * glare winner drives), at most once per `backoff`, never back onto the direct link it left for the relay. Off by
   * default (the caller's pair policy decides); never for a relay-only set.
   */
  void SetAutoUpgrade(bool on,
                      std::chrono::milliseconds backoff = std::chrono::milliseconds(kLivePathAutoUpgradeBackoffMs));

  /**
   * One media frame (MediaFrame.h, sealed by the caller) on the active path, from any thread: posted to the lane
   * (LaneFramePoster), never waiting for its turn. BadRequest for bytes that are no media frame; NotReady with no
   * path; Busy when the send queue is full. While the
   * peer's media close waits for its control word a frame is dropped quietly (OK).
   */
  LivePathRoe Send(std::vector<uint8_t> frame) const;
  /** A control message of the caller's (its session) on the active path's control channel; dropped with none. */
  void SendControl(std::vector<uint8_t> message);

  LivePathState State() const;
  LivePathCounters Counters() const;
  /**
   * What the call may send on its active path now (Amp's SendBudget; pp-specs traffic-classes TC006, "one controller
   * per bitrate"): the call's adaptation takes its audio and video budget from it. Any thread (the lane's published
   * stats). nullopt: no active path.
   */
  std::optional<pp::amp::LinkSendBudget> SendBudget() const;

  /**
   * Close every path of the set (its channels quietly; the peer reads a close without `bye` as a lost path).
   * `say_bye`: send the call's `bye` on the active path first (best effort, no ack), so the peer ends the call.
   */
  void Close(bool say_bye);

private:
  friend struct LivePathsImpl;
  LivePathSet(std::weak_ptr<LivePathsImpl> service, uint64_t id) : service_(std::move(service)), id_(id) {}
  std::weak_ptr<LivePathsImpl> service_;
  uint64_t id_ = 0;
};

/**
 * The mesh's live paths (README § A call's paths): a call's path MECHANICS, moved out of the call layer's
 * coordinator. One path set per call (its tag), many sets at once. A set's paths — active, candidate
 * (a migration in flight), retiring (draining after a switch), standby (warm) — are each a link with the call's control
 * and media channels on it, its kind (direct, punched, relayed), a generation and liveness stamps. The service opens
 * them through one port of `/pp/realtime/1.0.0` (LivePathPolicies: control and media by class), serves inbound ones,
 * migrates make-before-break, heartbeats and judges silence, fails over to the standby, falls back to the retiring path,
 * rebinds quietly onto another link to the peer, holds a lost set for its reconnect window, de-dupes media across
 * paths, and notices a direct link (link events). The call — hello, bye, glare, busy, keys and sealing, when to add a
 * standby or move — stays the caller's: it opens a set, sends its session messages with SendControl and hears them in
 * `on_control`.
 *
 * The wire is the call layer's (LivePathMessages.h): the same protocol id, classes, policies and path messages,
 * so a peer on either works with the other.
 *
 * Threading (docs/THREADING.md): its state lives on the Amp lane behind one lock, taken after the lane's (the lane
 * calls in with the io lock held) and never held while calling out — events and dones run after it is released.
 * Timers run on the lane: an io due tick on Amp's clock (or `Options::timer_clock`), so a VirtualClock harness drives
 * every one. Only the mesh's and Amp's supported surface: the port and the host's guest view of Amp (AmpGuest: the lane,
 * a due tick, the clock, LinksOfPeer, link events and published stats).
 *
 * Lifetime: made for one wiring, as a port (a rewire detaches its MeshPort: make a new one). `Stop` before the mesh
 * (its Amp runtime) stops, or a start or attach replaces it; the destructor stops it. Stop and Serve are setup and
 * teardown: an app thread, never the lane.
 */
class LivePaths : public std::enable_shared_from_this<LivePaths> {
public:
  struct Options {
    /**
     * The timers' overrides (v12, MeshLimits: active / standby heartbeat, active silence to fail over and to lose,
     * reconnect window, migrate timeout): each set field replaces the host's (Create(connectivity, …): its
     * MeshHost::Limits) or a Desktop's preset (Create(guest, …)). Other fields are not the live paths'.
     */
    MeshLimits limits{};
    /** Frames that may wait for the lane (LaneFramePoster), audio's and video's each. */
    size_t send_queue_cap = LaneFramePoster::kDefaultCap;
    /**
     * The clock the paths' timers read (it outlives the service). Null: Amp's. A product whose Amp clock is the wall
     * clock passes a monotonic one, so a wall-clock step neither stretches nor cuts a reconnect window.
     */
    const pp::adp::Clock* timer_clock = nullptr;
    /**
     * The product's protocol and its policies by class (v11.5): the mesh serves and opens it. No default (v12): the
     * caller names its own. Read by Create(connectivity, …) — a caller passing its own port chose the protocol there
     * (AmpLivePathPort(guest, protocol)). Create answers null for one that cannot carry the paths
     * (IsLivePathProtocol), an unset one included.
     */
    LivePathProtocol protocol{};
  };
  /**
   * An inbound set: its first control message was no path message (the peer's session hello). On the lane; Accept it
   * (once the call is admitted) or Close it. `peer_id` is the link's authenticated PeerId.
   */
  using InboundHandler = std::function<void(std::shared_ptr<LivePathSet> set, const std::string& peer_id,
                                            const std::vector<uint8_t>& first_message)>;

  /**
   * The product's: on `connectivity`'s wired mesh, through its port (MeshPort) of `options.protocol`. Null when not
   * wired, or without a protocol that can carry the paths. Setup thread.
   */
  static std::shared_ptr<LivePaths> Create(MeshConnectivity& connectivity, Options options);
  /**
   * On `guest` (the host's guest view of Amp: MeshHost::AmpGuest, AmpRuntime::Guest) through `port` (AmpLivePathPort for
   * a harness or a tool). The guest's runtime outlives the service.
   */
  static std::shared_ptr<LivePaths> Create(const pp::amp::AmpGuest& guest, std::shared_ptr<LivePathPort> port,
                                           Options options);
  static std::shared_ptr<LivePaths> Create(const pp::amp::AmpGuest& guest, std::shared_ptr<LivePathPort> port);
  /** Deprecated (v14.12), go at the next major: Create(runtime.Guest(), …). */
  static std::shared_ptr<LivePaths> Create(pp::amp::AmpRuntime& runtime, std::shared_ptr<LivePathPort> port,
                                           Options options);
  static std::shared_ptr<LivePaths> Create(pp::amp::AmpRuntime& runtime, std::shared_ptr<LivePathPort> port);

  ~LivePaths();
  LivePaths(const LivePaths&) = delete;
  LivePaths& operator=(const LivePaths&) = delete;

  /**
   * Serve `/pp/realtime/1.0.0`: an inbound control channel is held until its first message — a `migrate` / `path_add`
   * joins the set it names, anything else starts an inbound set (`on_inbound`) — and a media channel attaches by link
   * to its path. False when another port of the runtime serves the protocol.
   */
  bool Serve(InboundHandler on_inbound);
  void StopServing();

  /**
   * Open a set to `peer_id`: reach it as `spec` says and open the call's control channel on the reached link (class
   * RealtimeControl). `on_control_open` once, on the lane: OK when control is up (the caller then says its hello, and
   * `OpenMedia` after its answer), else why (the set is gone); NotStarted at once on the caller once stopped.
   * `within` bounds the whole open, up to ready; past it the set goes (`on_paths_gone(Timeout)`). Any thread.
   */
  std::shared_ptr<LivePathSet> Open(const std::string& peer_id, const LivePathSpec& spec, LivePathSetOptions options,
                                    std::chrono::milliseconds within, LivePathEvents events,
                                    LivePathDone on_control_open);

  /**
   * Close every set (no events), stop serving and ticking. Every done still pending answers NotStarted, inside the
   * stop (v11.4.1: also a call queued on the lane, which may never run now). Idempotent.
   */
  void Stop();
  bool Stopped() const;
  /** The sets now (inbound ones not yet accepted included). Any thread. */
  size_t SetCount() const;

  // --- Test seams ---------------------------------------------------------------------------------------------------
  /** Never answer `migrate` / `path_add` (as when the message is lost, or the peer stops answering). */
  void SetIgnorePathRequestsForTest(bool ignore);
  /** Send nothing (media, heartbeats) on paths of `kind`: the path goes quiet while its link stays up. */
  void SetSilencedKindForTest(PeerLinkKind kind);
  /** Inbound control channels held for their first message. */
  size_t PlaceholderCountForTest() const;

private:
  LivePaths() = default;
  std::shared_ptr<LivePathsImpl> impl_;
};

} // namespace pp::mesh
