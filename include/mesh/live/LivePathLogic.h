#pragma once

#include <bitset>
#include <climits>
#include <cstdint>
#include <string>

namespace pp::mesh {

// The decisions of a call's paths (pp-dude capability-repos CR031 step 8): pure functions of what the live paths saw,
// ported from comms' LiveBundleLogic (call-path-resilience k3/k4/K008/K014) with their values. `LivePaths` acts on
// them; every time is milliseconds on Amp's clock.

/** A path set's open (control → ready) when its caller gives no deadline; an inbound set's too. */
inline constexpr int64_t kLivePathConnectTimeoutMs = 15000;
/** An inbound control channel is held (a placeholder) this long for its first message. */
inline constexpr int64_t kLivePathPlaceholderTimeoutMs = 15000;
/** k3: a candidate path must be up and acknowledged within this, or the set stays where it is. */
inline constexpr int64_t kLivePathMigrateTimeoutMs = 5000;
/** k3: the default wait between automatic moves of a relayed set onto a direct link. */
inline constexpr int64_t kLivePathAutoUpgradeBackoffMs = 10000;
/** k4 (K008): the default time a set without any path waits for a new one before it is gone. */
inline constexpr int64_t kLivePathReconnectWindowMs = 30000;
/** k4 (K008): heartbeat cadence per path role, and when a silent path counts as dead. */
inline constexpr int64_t kLivePathActiveHeartbeatMs = 500;
inline constexpr int64_t kLivePathStandbyHeartbeatMs = 10000;
inline constexpr int64_t kLivePathActiveSilenceFailoverMs = 1500;
/**
 * With no standby to fail over to, a path silent this long while the peer heartbeats is lost (the reconnect window
 * follows): the peer's app died or its network went, and the link under the path can take most of a minute to notice.
 */
inline constexpr int64_t kLivePathActiveSilenceLostMs = 3000;
inline constexpr int64_t kLivePathStandbyStaleMs = 25000;
/**
 * k7: a set that lost its path while the peer is still connected on another link moves there quietly; the loss is
 * reported only if that has not landed by then.
 */
inline constexpr int64_t kLivePathQuietRebindGraceMs = 1000;
/** After a failover, silence alone does not switch again for this long (the peer is still moving). */
inline constexpr int64_t kLivePathFailoverHoldDownMs = 3000;
/**
 * K014: the peer closed the active path's media channel while its control channel is up. The media channel's CLOSE is
 * best effort and can overtake the reliable `bye` sent before it, so the path waits this long for the control channel's
 * word (the caller's `bye`, or its close) before it counts as lost.
 */
inline constexpr int64_t kLivePathByeAwaitMs = 1500;
/** k3: after a switch the old path is released once media arrived on the new one and this long passed ... */
inline constexpr int64_t kLivePathRetireAfterSwitchMs = 1000;
/** ... or after this long regardless (a muted / silent peer). */
inline constexpr int64_t kLivePathRetireAtMostMs = 5000;
/** A retiring path whose release was never acknowledged is dropped after this. */
inline constexpr int64_t kLivePathRetireAbandonMs = 10000;

/** Which of a set's paths holds a channel. */
enum class LivePathSlot : uint8_t {
  /** The path media is sent on. */
  Active = 0,
  /** A migration's or `path_add`'s path being brought up. */
  Candidate,
  /** The path the set just left, draining until its release. */
  Retiring,
  /** The warm fallback. */
  Standby,
};

/** A channel of one of a set's paths closed (either end, any reason). */
struct LiveChannelCloseInput {
  /** The control channel never said its first message (an inbound placeholder). */
  bool placeholder = false;
  LivePathSlot slot = LivePathSlot::Active;
  /** The set is ready (its active path has control and media) — a live call. */
  bool ready = false;
  /** The peer closed or reset the channel (`peer_close` / `peer_reset`). */
  bool remote_terminal = false;
};

enum class LiveChannelCloseAction : uint8_t {
  /** It carried nothing yet: drop the placeholder. */
  DropPlaceholder = 0,
  /** The migration (or standby add) failed: the set stays where it is. */
  AbandonCandidate,
  /** Expected while (or after) the old path is released — never a failure. */
  DropRetiring,
  /** The set loses its standby only. */
  DropStandby,
  /** K014: a ready set's active path closed under it — DecideLiveActiveClose says what next. */
  ActivePathClosed,
  /** A set that is not ready yet goes, unreported as the peer's (a local or link-side close). */
  TearDown,
  /** A set that is not ready yet goes: the peer closed or reset the channel. */
  TearDownByPeer,
};

/** Where a closed channel's set goes: by the path that held it, then whether the set is ready. */
LiveChannelCloseAction RouteLiveChannelClose(const LiveChannelCloseInput& in);

/** K014: a channel of a ready set's active path closed — not by this end. */
struct LiveActiveCloseInput {
  bool media = true;
  /** The peer closed or reset the channel (vs. the link going or a write failing). */
  bool remote_close = false;
  /** The active path still has its control channel. */
  bool control_open = false;
  /** The path the set just left is still draining on a live link. */
  bool retiring_alive = false;
  /** A warm standby on a live link. */
  bool standby_alive = false;
};

enum class LiveActiveCloseAction : uint8_t {
  /** Drop the media channel and wait (kLivePathByeAwaitMs) for the control channel's word. */
  AwaitControl,
  /** Back onto the path the set just left. */
  FallBackToRetiring,
  /** TX onto the standby. */
  FailOverToStandby,
  /** No path left: the reconnect window. */
  PathLost,
};

/**
 * K014: a close the peer did not announce (its caller's `bye`) is a lost path — never the call's end: the path falls
 * back, fails over, or waits for a new one exactly as for a dead link.
 */
LiveActiveCloseAction DecideLiveActiveClose(const LiveActiveCloseInput& in);

struct LiveFailoverInput {
  bool active_link_lost = false;
  /** Since anything (heartbeat, control, media) arrived on the active path. */
  int64_t active_silence_ms = 0;
  /** The peer sends heartbeats (seen at least one on this set): silence then means a dead path. */
  bool peer_heartbeats = false;
  bool have_standby = false;
  bool standby_link_alive = false;
  int64_t standby_silence_ms = 0;
  /** Since this end last failed over (large when never). */
  int64_t since_failover_ms = INT64_MAX;
  /** K014: the path waits for its control channel's word: silence decides nothing meanwhile; a lost link still does. */
  bool awaiting_bye = false;
  /** The active path silent this long fails over, and is lost (MeshLimits; the presets' are these). */
  int64_t silence_failover_ms = kLivePathActiveSilenceFailoverMs;
  int64_t silence_lost_ms = kLivePathActiveSilenceLostMs;
};

/**
 * k4 failover: switch TX to the standby when the active path is lost, or silent 1.5 s while the peer is known to
 * heartbeat (a muted mic still heartbeats — only a dead path goes quiet) and no word is awaited. Never onto a standby
 * that is itself gone or stale.
 */
bool ShouldFailOverToStandby(const LiveFailoverInput& in);

/** k4: the active path is lost and there is no failover — its link went, or it went silent. */
bool ShouldEnterPathLost(const LiveFailoverInput& in);

/**
 * Receive-side seq de-dupe for one media channel (k3): while two paths overlap a frame can arrive on both. Remembers
 * the last kWindow seqs below the highest seen; a seq more than kWindow behind the highest is a sender restart,
 * accepted and re-anchored.
 */
class LiveSeqWindow {
public:
  static constexpr uint32_t kWindow = 1024;
  /** True the first time `seq` is seen (deliver), false for a duplicate. */
  bool Accept(uint32_t seq);

private:
  bool have_ = false;
  uint32_t highest_ = 0;
  std::bitset<kWindow> seen_; // bit i = highest_ - i
};

struct LiveRetiringInput {
  bool link_lost = false;
  int64_t since_switch_ms = 0;
  /** This end drove the switch (it releases the old path; the peer acknowledges). */
  bool drove_switch = false;
  bool release_sent = false;
  bool can_send = false;
  /** Media arrived on the new path since the switch. */
  bool rx_since_switch = false;
};

enum class LiveRetiringAction : uint8_t { Keep, Drop, SendRelease };

/** k3 make-before-break: what happens to the path a set just left. */
LiveRetiringAction DecideLiveRetiring(const LiveRetiringInput& in);

/**
 * The migration glare winner (and quiet rebind's driver): the call's offerer beats its answerer; with equal roles the
 * greater PeerId wins; without both PeerIds nobody claims a win. Antisymmetric, as comms' LocalWinsPairGlareForRoles.
 */
bool LocalWinsLivePathGlare(bool local_offerer, bool remote_offerer, const std::string& local_peer_id,
                            const std::string& remote_peer_id);

} // namespace pp::mesh
