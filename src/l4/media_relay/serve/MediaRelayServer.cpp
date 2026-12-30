#include "mesh/l4/media_relay/serve/MediaRelayServer.h"

#include "mesh/l4/media_relay/MediaRelayErr.h"

#include "mesh/l4/shared/ChannelSessionSlot.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"
#include "mesh/l4/shared/WireVersion.h"
#include "amp/link/IoLaneMutex.h"
#include "amp/L3/ChannelSession.h"
#include "mesh/l4/media_relay/MediaRelayBundleLogic.h"
#include "mesh/l4/media_relay/MediaRelayFrames.h"
#include "mesh/l4/media_relay/MediaRelayLogic.h"
#include "mesh/l4/media_relay/MediaRelayPublishers.h"
#include "mesh/l4/media_relay/MediaRelaySeat.h"
#include "mesh/l4/media_relay/MediaRelaySeatKeys.h"
#include "mesh/l4/media_relay/MediaRelayVideoLevels.h"
#include "mesh/l4/media_relay/serve/MediaRelayAttachSm.h"
#include "common/ValueJson.h"
#include "common/metrics/MetricsRegistry.h"
#include "common/Lifetime.h"
#include "mesh/shared/LaneFramePoster.h"

#include <algorithm>
#include <deque>
#include <tuple>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>
namespace pp::mesh {

namespace {

using Clock = std::chrono::steady_clock;
/** See Impl::empty_session_grace. */
constexpr std::chrono::milliseconds kEmptySessionGrace{60000};
/** At most one publishers sync per session for links its keys changed, per this (Impl::SyncPublishersSoonLocked). */
constexpr std::chrono::milliseconds kPublishersSyncSpacing{50};

std::vector<uint8_t> JsonToBody(const std::string& json_utf8) {
  return std::vector<uint8_t>(json_utf8.begin(), json_utf8.end());
}

std::string BodyToJson(const std::vector<uint8_t>& body) {
  return std::string(body.begin(), body.end());
}

/** Unguessable (a counter was "s1", "s2", …): it is what lets an accepted channel attach. */
std::string MakeSessionToken() {
  return NewMediaRelayId("s-");
}

} // namespace

namespace {

/** Operator metrics (media relay). */
struct MediaRelayMetrics {
  MetricCounter& frames_received;
  MetricCounter& bytes_received;
  MetricCounter& frames_forwarded;
  MetricCounter& bytes_forwarded;
  MetricCounter& dropped_stale;
  MetricCounter& dropped_not_carried;
  MetricCounter& dropped_not_attached;
  /** Frames not sent to a participant whose data lane is not open (media never goes on its control channel). */
  MetricCounter& dropped_no_lane;
  /** Media frames that came on a participant's control channel, not its lane: dropped. */
  MetricCounter& dropped_control_channel;
  /** Video above the lowest level a congested subscriber asked for: not sent to it (TC008). */
  MetricCounter& dropped_congested;
  /** Data-track repairs (TC009), by seq: answered from the window, asked of the publisher, or neither (no publisher). */
  MetricCounter& repairs_answered;
  MetricCounter& repairs_asked;
  MetricCounter& repairs_missed;
  /** Frames that came on a participant's data lane. */
  MetricCounter& frames_data_lane;
  MetricCounter& quotes_issued;
  MetricCounter& quotes_refused_admission;
  MetricCounter& quotes_refused_video_level;
  MetricCounter& quotes_refused_busy;
  MetricCounter& attaches_ok;
  MetricCounter& attaches_refused;

  /** Its series exist (at 0) from the start. */
  static MediaRelayMetrics In(MetricsRegistry& r) {
    {
      const char* frames = "Media relay data frames.";
      const char* bytes = "Media relay data frame bytes.";
      const char* dropped = "Media relay frames dropped, by reason.";
      const char* quotes = "Media relay quotes, by result.";
      const char* attaches = "Media relay attaches, by result.";
      const char* repairs = "Media relay data-track repairs (seqs asked for), by result.";
      return MediaRelayMetrics{
          r.Counter("pp_media_relay_frames_total", frames, {{"direction", "received"}}),
          r.Counter("pp_media_relay_bytes_total", bytes, {{"direction", "received"}}),
          r.Counter("pp_media_relay_frames_total", frames, {{"direction", "forwarded"}}),
          r.Counter("pp_media_relay_bytes_total", bytes, {{"direction", "forwarded"}}),
          r.Counter("pp_media_relay_dropped_frames_total", dropped, {{"reason", "stale"}}),
          r.Counter("pp_media_relay_dropped_frames_total", dropped, {{"reason", "not_carried"}}),
          r.Counter("pp_media_relay_dropped_frames_total", dropped, {{"reason", "not_attached"}}),
          r.Counter("pp_media_relay_dropped_frames_total", dropped, {{"reason", "no_lane"}}),
          r.Counter("pp_media_relay_dropped_frames_total", dropped, {{"reason", "control_channel"}}),
          r.Counter("pp_media_relay_dropped_frames_total", dropped, {{"reason", "congested"}}),
          r.Counter("pp_media_relay_data_repairs_total", repairs, {{"result", "answered"}}),
          r.Counter("pp_media_relay_data_repairs_total", repairs, {{"result", "asked"}}),
          r.Counter("pp_media_relay_data_repairs_total", repairs, {{"result", "missed"}}),
          r.Counter("pp_media_relay_lane_frames_total", "Media relay data frames received, by lane.",
                    {{"lane", "data"}}),
          r.Counter("pp_media_relay_quotes_total", quotes, {{"result", "issued"}}),
          r.Counter("pp_media_relay_quotes_total", quotes, {{"result", "refused_admission"}}),
          r.Counter("pp_media_relay_quotes_total", quotes, {{"result", "refused_video_level"}}),
          r.Counter("pp_media_relay_quotes_total", quotes, {{"result", "refused_busy"}}),
          r.Counter("pp_media_relay_attaches_total", attaches, {{"result", "ok"}}),
          r.Counter("pp_media_relay_attaches_total", attaches, {{"result", "refused"}}),
      };
    }
  }
};

} // namespace

struct MediaRelayServer::Impl {
  explicit Impl(MetricsRegistry& registry) : metrics(MediaRelayMetrics::In(registry)) {}

  pp::amp::AmpRuntime* runtime = nullptr;
  /** This mesh's operator metrics (its MeshHost's registry). */
  MediaRelayMetrics metrics;
  mutable std::mutex mu;
  MediaRelayAdmissionPolicy admission;
  /** What quotes offer (SetTerms), and per quote (SetQuoteHook); under `mu`. */
  MediaRelayTerms terms;
  MediaRelayQuoteHook quote_hook;
  /** Whether this node is unreachable from outside now (SetUnreachable); under `mu`. */
  std::function<bool()> unreachable;
  /** Told when `serve_inbound` changes (SetOnServeChanged); under `mu`. */
  std::function<void()> on_serve_changed;
  MediaRelayVideoPolicy video_policy;
  MediaRelayDataPolicy data_policy;
  /** The node's service levels (MeshHost's); null: none said. */
  std::atomic<ServiceLoadMonitor*> load{nullptr};
  std::atomic<bool> started{false};
  std::atomic<bool> stopped{true};
  std::atomic<bool> serve_inbound{true};
  pp::amp::AmpRuntime::IoTickId io_tick_id = 0;
  /** PostIo(raw Impl*) — Invalidate on AbortInflight (Stop calls Abort). */
  pp::Lifetime deferred;
  /** IoTick / protocol handler — Invalidate only on Stop (survives mid-life Abort). */
  pp::Lifetime lifetime;
  /** SendLocal's fan-outs onto the io lane: posted, never waiting for its turn. */
  MediaLanePosters frame_poster;

  struct HostParticipant {
    std::string peer_id;
    std::shared_ptr<pp::amp::ChannelSession> channel;
    /**
     * Its data lane (kMediaRelayDataProtocolId) once it opened one: media to
     * and from it goes there. Until then — and for a participant behind a
     * circuit — `channel` carries the media too.
     */
    std::shared_ptr<pp::amp::ChannelSession> data_channel;
    /** Set for the local participant (this node's client): frames go here, not to a channel. */
    FrameHandler local_on_frame;
    /** The local participant as a publisher: repairs asked of it (its data channel, the seqs). */
    std::function<void(uint16_t, std::vector<uint32_t>)> local_on_repair;
    std::unordered_set<uint64_t> subscriptions;
    std::unordered_map<uint64_t, uint32_t> last_lossy_seq;
    /** Video levels this participant may publish here; nullopt = any (the local participant). */
    std::optional<std::vector<uint8_t>> video_levels;
    /** Its quote agreed to carry its data channels (the local participant: always). */
    bool data = false;
    /** Its quote asked to be told who publishes in its session (the local participant: once it set a handler). */
    bool publishers = false;
    /** The local participant's publishers handler (SetLocalPublishersHandler). */
    std::function<void(const MediaRelayPublishers&)> local_on_publishers;
    /** The streams it publishes here, as their first frames came: at most kMediaRelayMaxAnnouncedStreamsPerParticipant. */
    std::unordered_set<uint32_t> published;
    /** Its recent data frames, to answer repairs (TC009). */
    MediaRelayDataWindow data_window;
    /** Its attach's place among all attaches here: the peer's newest one is the one its data lane belongs to. */
    uint64_t attach_seq = 0;
    /** Its keys, by their ids (control v2); none for an older seat (v1), which holds no key. */
    std::optional<MediaRelaySeatKeys> keys;
    /** The control version its attach spoke: what the relay sends it speaks it too. */
    int wire_version = kMediaRelayWireVersion;
    /** The streams it was told of (`publishers`): those its linked seats publish. */
    std::unordered_set<uint32_t> announced;
    /** The link its data lane rides (its send budget: TC008). Invalid until a lane is bound. */
    pp::amp::LinkHandle lane_link{};
    /** Whether that link was congested when last asked, and when (one look per kCongestionLookMs). */
    bool lane_congested = false;
    int64_t congestion_looked_ms = -1;
  };

  struct HostSession {
    /** Its name here, as the wire writes it (MediaRelayNameText): every seat under it is this session. */
    std::string name;
    std::string session_token;
    /**
     * It admits older seats (`legacy_attach` when its first seat came, read again by a seat that finds it empty): v1
     * and v2 seats alike, every seat linked to every other. Otherwise only keyed seats, linked by their keys.
     */
    bool legacy = true;
    /** When a key one of its seats moved past next stops being live (its links may change then). */
    std::optional<Clock::time_point> next_key_expiry;
    std::vector<std::shared_ptr<HostParticipant>> participants;
    /** Set while the session has no participants; it is dropped once the grace has passed. */
    std::optional<Clock::time_point> empty_since;
    /** When its seats' links last changed what they were told of publishers (SyncPublishersSoonLocked). */
    Clock::time_point publishers_synced{};
    /** A link changed since, and what each seat knows of publishers is due at the io tick once the spacing passed. */
    bool publishers_due = false;
  };

  /** Quotes issued and not yet accepted — expire / capped. */
  MediaRelayQuoteBook quotes;
  std::unordered_map<std::string, std::shared_ptr<HostSession>> hosts_by_name;
  /** Group calls hosted at most (the operator's capacity; under `mu`). */
  size_t max_sessions = kMediaRelayServeMaxSessions;
  std::shared_ptr<HostParticipant> local_part_;
  std::shared_ptr<HostSession> local_session_;
  std::string local_peer_id_;
  /** Bytes relayed for others: from a remote participant to a remote participant (this server). */
  std::atomic<uint64_t> relayed_bytes{0};
  /** Host sessions begun since start (MediaRelayRuntimeStats::sessions_started_total). */
  std::atomic<uint64_t> sessions_started{0};
  /** Attaches so far (`mu`): each participant's attach_seq. */
  uint64_t attaches_so_far = 0;
  /** Whether a new session admits older seats (SetLegacyAttach; under `mu`). */
  bool legacy_attach = true;
  /** How long a key a seat moved past stays live (the contract's G; a test's own). */
  std::chrono::milliseconds key_grace{kMediaRelayKeyGrace};
  /** How many peers' seats a key takes (the contract's P; a test's own). */
  size_t peers_per_key = kMediaRelayServeMaxParticipants;
  /** How many seats a name holds (the contract's 4 × P; a test's own). */
  size_t seats_per_name = kMediaRelaySeatsPerName;
  /** At most one publishers sync per session for its links' changes, per this (kPublishersSyncSpacing; a test's own). */
  std::chrono::milliseconds publishers_sync_spacing{kPublishersSyncSpacing};
  /** SetHoldKeyAnswersForTest: `key` acks held, oldest first, until released (a relay slow to answer). */
  bool hold_key_answers = false;
  std::deque<std::pair<std::shared_ptr<pp::amp::ChannelSession>, int>> held_key_answers;

  void PostIo(std::function<void()> task) {
    if (!runtime || !task) {
      return;
    }
    deferred.Post([rt = runtime](std::function<void()> t) { rt->PostToIo(std::move(t)); }, std::move(task));
  }

  /** Io tick. At the runtime's cadence while sessions or quotes are kept (their expiries); idle without. */
  std::chrono::milliseconds Tick() {
    std::lock_guard lock(mu);
    const auto now = Clock::now();
    quotes.Expire(now);
    DropEmptySessionsLocked(now);
    ExpireSeatKeysLocked(now);
    SyncPublishersDueLocked(now);
    // Also between requests: other services' replies say this level ("loads"), and a level only a request moved
    // would stay full after the calls ended, with no one asking again.
    (void)PublishLoadLocked();
    return hosts_by_name.empty() && quotes.size() == 0 ? pp::amp::AmpRuntime::kIoTickIdle
                                                       : std::chrono::milliseconds(0);
  }

  /**
   * How long a session outlives its last participant. Call-scoped admission lets a non-contact
   * join a call while its session exists: when every participant drops at once (the hop's links
   * flap, a path migration), they re-attach within the grace in any order; after it the call is
   * over, and a new session for the call id needs contact admission again.
   */
  std::chrono::milliseconds empty_session_grace{kEmptySessionGrace};
  /** SetResetDataLanesForTest: lanes still to reset as they open. */
  std::atomic<int> reset_lanes_for_test{0};

  /** Requires `mu`. Keys seats moved past whose grace ended stop linking: the publishers each seat knows follow. */
  void ExpireSeatKeysLocked(const Clock::time_point now) {
    for (auto& [name, session] : hosts_by_name) {
      if (!session || !session->next_key_expiry || now < *session->next_key_expiry) {
        continue;
      }
      for (const auto& p : session->participants) {
        if (p && p->keys) {
          (void)p->keys->Expire(now);
        }
      }
      RecomputeKeyExpiryLocked(*session);
      SyncPublishersSoonLocked(*session, now);
    }
  }

  /**
   * Requires `mu`. A key moved or stopped being live, so links changed: what each seat knows of publishers follows, at
   * once, or at most once per `publishers_sync_spacing` for a session (each sync reads every pair of its seats, and a
   * seat may send keys back to back). Media and repairs read the links frame by frame and follow at once either way.
   */
  void SyncPublishersSoonLocked(HostSession& session, const Clock::time_point now) {
    if (now - session.publishers_synced >= publishers_sync_spacing) {
      SyncPublishersLocked(session);
      session.publishers_synced = now;
      session.publishers_due = false;
    } else {
      session.publishers_due = true;
    }
  }

  /** Requires `mu`. Io tick: the syncs SyncPublishersSoonLocked put off, once their spacing passed. */
  void SyncPublishersDueLocked(const Clock::time_point now) {
    for (auto& [name, session] : hosts_by_name) {
      if (session && session->publishers_due && now - session->publishers_synced >= publishers_sync_spacing) {
        SyncPublishersLocked(*session);
        session->publishers_synced = now;
        session->publishers_due = false;
      }
    }
  }

  /** Requires `mu`. */
  void DropEmptySessionsLocked(const Clock::time_point now) {
    for (auto it = hosts_by_name.begin(); it != hosts_by_name.end();) {
      const auto& session = it->second;
      const bool expired = session && session->participants.empty() && session->empty_since &&
                           now - *session->empty_since >= empty_session_grace;
      it = expired ? hosts_by_name.erase(it) : std::next(it);
    }
  }

  static void EraseParticipant(HostSession& session, const HostParticipant* part) {
    session.participants.erase(
        std::remove_if(session.participants.begin(), session.participants.end(),
                       [part](const std::shared_ptr<HostParticipant>& p) { return p.get() == part; }),
        session.participants.end());
  }

  /**
   * Requires `mu`. Erase `part`; a session left without participants is dropped after the empty
   * grace (DropEmptySessionsLocked) — not the local hop's own session while it is attached.
   */
  void EraseParticipantLocked(const std::shared_ptr<HostSession>& session, const HostParticipant* part) {
    if (part && part->data_channel) {
      // Closed on the io lane, not under `mu`: its closed callback comes back
      // here.
      PostIo([channel = part->data_channel]() mutable { CloseQuietSlot(channel); });
    }
    const bool member = std::any_of(session->participants.begin(), session->participants.end(),
                                    [part](const std::shared_ptr<HostParticipant>& p) { return p.get() == part; });
    EraseParticipant(*session, part);
    if (member) {
      // Its streams leave for the seats it was linked to, but for one another linked seat still publishes.
      RecomputeKeyExpiryLocked(*session);
      SyncPublishersLocked(*session);
    }
    if (session->participants.empty() && session != local_session_ && !session->empty_since) {
      session->empty_since = Clock::now();
    }
  }

  /**
   * A participant's channel ended — the peer closed or reset it, its link dropped, or the peer
   * vanished: release the participant. Amp reports that only to the channel's closed callback
   * (never as a frame error), and a participant that left without `detach` used to stay in its
   * session for the node's lifetime. Posted: the channel can close while `mu` is held (Reject).
   */
  void ReleaseParticipantOf(std::shared_ptr<pp::amp::ChannelSession> channel) {
    if (!runtime || !channel) {
      return;
    }
    lifetime.Post([rt = runtime](std::function<void()> t) { rt->PostToIo(std::move(t)); },
                  [this, channel = std::move(channel)] {
                    std::lock_guard lock(mu);
                    std::shared_ptr<HostSession> host;
                    std::shared_ptr<HostParticipant> part;
                    if (FindParticipantByChannel(channel.get(), host, part)) {
                      EraseParticipantLocked(host, part.get());
                    }
                  });
  }

  /** Requires `mu`. */
  void DetachLocalLocked() {
    std::shared_ptr<HostSession> session = local_session_;
    if (local_part_) {
      local_part_->local_on_frame = nullptr;
      local_part_->local_on_repair = nullptr;
      local_part_->local_on_publishers = nullptr;
      local_part_->publishers = false;
    }
    const std::shared_ptr<HostParticipant> part = std::move(local_part_);
    local_session_.reset();
    local_peer_id_.clear();
    if (part && session) {
      EraseParticipantLocked(session, part.get());
    }
  }

  /**
   * Requires `mu`. Whether `a` and `b` are linked (MEDIA_FRAMES § Keys and links): forwarded to each other, told of
   * each other's streams, asked and answered each other's repairs. In a session that admits older seats every seat is
   * linked to every other; otherwise two seats are linked while some key is live for both.
   */
  static bool LinkedLocked(const HostSession& session, const HostParticipant& a, const HostParticipant& b,
                           const Clock::time_point now) {
    if (session.legacy) {
      return true;
    }
    return a.keys && b.keys && MediaRelaySeatKeys::Linked(*a.keys, *b.keys, now);
  }

  /** Requires `mu`. When the next key a seat of `session` moved past stops being live. */
  static void RecomputeKeyExpiryLocked(HostSession& session) {
    session.next_key_expiry.reset();
    for (const auto& p : session.participants) {
      if (p && p->keys) {
        if (const auto next = p->keys->NextExpiry();
            next && (!session.next_key_expiry || *next < *session.next_key_expiry)) {
          session.next_key_expiry = next;
        }
      }
    }
  }

  /** Requires `mu`. The streams `part` is to know of: those its linked seats publish, but none it publishes itself. */
  static std::unordered_set<uint32_t> StreamsForLocked(const HostSession& session, const HostParticipant& part,
                                                       const Clock::time_point now) {
    std::unordered_set<uint32_t> streams;
    for (const auto& p : session.participants) {
      if (!p || p.get() == &part || !LinkedLocked(session, part, *p, now)) {
        continue;
      }
      for (const uint32_t stream_id : p->published) {
        if (!part.published.contains(stream_id)) {
          streams.insert(stream_id);
        }
      }
    }
    return streams;
  }

  /**
   * Requires `mu`. Tell `part` of `change`, on the io lane after `mu` is released, in the order the changes were made (a
   * lane's posts run in order): a seat hears a stream join before it leaves, and its attach's full set before any change.
   */
  void SendPublishersLocked(const HostParticipant& part, MediaRelayPublishers change) {
    std::sort(change.joined.begin(), change.joined.end());
    std::sort(change.left.begin(), change.left.end());
    std::shared_ptr<pp::amp::ChannelSession> channel = part.local_on_publishers ? nullptr : part.channel;
    auto local = part.local_on_publishers;
    if (!channel && !local) {
      return;
    }
    PostIo([channel, local, version = part.wire_version, change = std::move(change)] {
      if (local) {
        local(change);
      } else if (channel) {
        (void)channel->Send(JsonToBody(common::DumpJson(MediaRelayPublishersToJson(change, version))));
      }
    });
  }

  /**
   * Requires `mu`. Bring what each seat of `session` that asked was told to what its links give it now: a stream joins
   * when a linked seat first publishes it or a link to its publisher comes, and leaves when the last linked seat that
   * publishes it leaves or its link goes.
   */
  void SyncPublishersLocked(HostSession& session) {
    const auto now = Clock::now();
    for (const auto& p : session.participants) {
      if (!p || !p->publishers) {
        continue;
      }
      std::unordered_set<uint32_t> streams = StreamsForLocked(session, *p, now);
      MediaRelayPublishers change;
      for (const uint32_t stream_id : streams) {
        if (!p->announced.contains(stream_id)) {
          change.joined.push_back(stream_id);
        }
      }
      for (const uint32_t stream_id : p->announced) {
        if (!streams.contains(stream_id)) {
          change.left.push_back(stream_id);
        }
      }
      if (change.joined.empty() && change.left.empty()) {
        continue;
      }
      p->announced = std::move(streams);
      SendPublishersLocked(*p, std::move(change));
    }
  }

  /**
   * Requires `mu`. `part`'s frame of `stream_id` came: its first announces the stream to its linked seats (when no other
   * linked seat already publishes it). A participant that has left, or one past its cap, announces nothing.
   */
  void NotePublishedLocked(HostSession& session, HostParticipant& part, const uint32_t stream_id) {
    if (part.published.contains(stream_id) || part.published.size() >= kMediaRelayMaxAnnouncedStreamsPerParticipant ||
        std::none_of(session.participants.begin(), session.participants.end(),
                     [&](const std::shared_ptr<HostParticipant>& p) { return p.get() == &part; })) {
      return;
    }
    part.published.insert(stream_id);
    SyncPublishersLocked(session);
  }

  /** Requires `mu`. The full set to `part` (attach, or the local participant's handler set): what its links give it. */
  void AnnounceAllToLocked(const HostSession& session, HostParticipant& part) {
    if (!part.publishers) {
      return;
    }
    part.announced = StreamsForLocked(session, part, Clock::now());
    MediaRelayPublishers all;
    all.all = true;
    all.joined.assign(part.announced.begin(), part.announced.end());
    SendPublishersLocked(part, std::move(all));
  }

  /**
   * Fan-out must not run while `mu` is held across callbacks / Send.
   * Snapshot participants under lock (the same pattern as the former relay runtime's fan-out).
   */
  /** `from_remote`: the frame came from a remote participant (not this node's own media). */
  void Fanout(const std::shared_ptr<HostSession>& session, const std::shared_ptr<HostParticipant>& from,
              const bool from_remote, const MediaDataFrame& frame, const std::vector<uint8_t>& body) {
    if (!session || !from) {
      return;
    }
    const std::string& from_peer = from->peer_id;
    const auto now = Clock::now();
    const uint64_t key = MediaRelaySubKey(frame.stream_id, frame.channel_id);
    std::vector<std::shared_ptr<HostParticipant>> parts;
    {
      std::lock_guard lock(mu);
      parts = session->participants;
    }
    for (const auto& part : parts) {
      if (!part || part->peer_id == from_peer) {
        continue;
      }
      FrameHandler on_frame;
      std::shared_ptr<pp::amp::ChannelSession> channel;
      {
        std::lock_guard lock(mu);
        if (part->subscriptions.find(key) == part->subscriptions.end() || !LinkedLocked(*session, *from, *part, now)) {
          continue; // not subscribed, or not linked to its publisher (its subscription kept for when the link returns)
        }
        if (frame.channel_type == MediaChannelType::LatestLossy) {
          auto it = part->last_lossy_seq.find(key);
          if (ShouldDropStaleLossyFrame(it != part->last_lossy_seq.end(),
                                        it != part->last_lossy_seq.end() ? it->second : 0, frame.seq, frame.mark)) {
            metrics.dropped_stale.Inc();
            continue;
          }
          part->last_lossy_seq[key] = frame.seq;
        }
        if (part->local_on_frame) {
          on_frame = part->local_on_frame;
        } else if (part->data_channel) {
          // A subscriber whose link is congested gets one level of a stream's video, the lowest it asked for: the rest
          // would only wait and be dropped at its deadline (pp-specs traffic-classes TC008).
          if (frame.channel_type == MediaChannelType::LatestLossy && LaneCongestedLocked(*part) &&
              !LowestSubscribedLevel(*part, frame.stream_id, frame.channel_id)) {
            metrics.dropped_congested.Inc();
            continue;
          }
          channel = part->data_channel; // media rides the lane only, never the control channel
        } else {
          metrics.dropped_no_lane.Inc();
          continue;
        }
      }
      metrics.frames_forwarded.Inc();
      metrics.bytes_forwarded.Inc(body.size());
      if (on_frame) {
        if (frame.payload.empty() && body.size() > MediaFrameHeaderBytes(frame)) {
          // The local participant takes the frame itself; a remote sender's was decoded header-only (its extensions
          // as they came, so the header — the seal's associated data — is the sender's).
          if (auto full = DecodeMediaDataFrame(body)) {
            on_frame(*full);
          }
        } else {
          on_frame(frame);
        }
        continue;
      }
      if (channel) {
        // From the bytes as they came: with nothing queued ahead the mux encodes straight from them, no copy per member.
        // Audio or video, the frame's own class; a remote participant's is relayed for it (forwarded: after this node's
        // own of its tier, within the forwarding share — traffic-classes TC008).
        (void)channel->Send(std::span<const uint8_t>(body), MediaTrafficClassOf(frame.channel_id, frame.channel_type),
                            from_remote ? pp::amp::TrafficOrigin::Forwarded : pp::amp::TrafficOrigin::Own);
        if (from_remote) {
          relayed_bytes.fetch_add(body.size(), std::memory_order_relaxed);
        }
      }
    }
  }

  static void SendAck(pp::amp::ChannelSession& channel, const char* op, const int version) {
    common::Object ack;
    ack.set("v", int64_t{version});
    ack.set("ok", true);
    ack.set("op", op);
    channel.Send(JsonToBody(common::DumpJson(ack)));
  }

  /** Requires `mu` held. */
  bool HandleParticipantControl(const std::shared_ptr<HostSession>& session,
                                const std::shared_ptr<HostParticipant>& part, const common::Object& root) {
    const std::string op = root.getString("op").value_or("");
    const uint32_t stream_id = static_cast<uint32_t>(root.getNonNegInt("stream_id").value_or(0));
    const uint16_t channel_id = static_cast<uint16_t>(root.getNonNegInt("channel_id").value_or(0));
    if (op == "subscribe") {
      if (part->subscriptions.size() >= kMediaRelayMaxSubscriptionsPerParticipant &&
          !part->subscriptions.contains(MediaRelaySubKey(stream_id, channel_id))) {
        return true; // full: ignored, no ack
      }
      part->subscriptions.insert(MediaRelaySubKey(stream_id, channel_id));
      if (part->channel) {
        SendAck(*part->channel, "subscribe", part->wire_version);
      }
      return true;
    }
    if (op == "unsubscribe") {
      part->subscriptions.erase(MediaRelaySubKey(stream_id, channel_id));
      if (part->channel) {
        SendAck(*part->channel, "unsubscribe", part->wire_version);
      }
      return true;
    }
    if (op == "detach") {
      if (part->channel) {
        SendAck(*part->channel, "detach", part->wire_version);
        CloseQuietSlot(part->channel);
      }
      EraseParticipantLocked(session, part.get());
      return false;
    }
    if (op == "key") {
      HandleKeyLocked(*session, *part, root);
      return true;
    }
    return true;
  }

  /**
   * Requires `mu`. A seat's `key`: its next key (MEDIA_FRAMES § Keys and links). Only that seat's keys change, and only
   * forward: the current key or one it moved past is answered `ok` and changes nothing. Never refused for room. An older
   * seat (v1) holds no key: `bad_request`, and it keeps its seat.
   */
  void HandleKeyLocked(HostSession& session, HostParticipant& part, const common::Object& root) {
    if (!part.channel) {
      return;
    }
    if (!part.keys) {
      SendRefusal(*part.channel, MediaRelayRefusal::BadRequest, "key: an older seat holds no key", part.wire_version,
                  "key");
      return;
    }
    auto seat_key = MediaRelaySeatKeyFromText(root.getString("seat_key").value_or(""));
    if (!seat_key) {
      SendRefusal(*part.channel, MediaRelayRefusal::BadRequest, "key: seat_key does not read", part.wire_version,
                  "key");
      return;
    }
    if (part.keys->Key(MediaRelayKeyIdOf(*seat_key), Clock::now(), key_grace) == MediaRelaySeatKeys::KeyResult::Moved) {
      RecomputeKeyExpiryLocked(session);
      SyncPublishersSoonLocked(session, Clock::now());
    }
    if (hold_key_answers) {
      held_key_answers.emplace_back(part.channel, part.wire_version);
      return;
    }
    SendAck(*part.channel, "key", part.wire_version);
  }

  /** A frame on an attached participant's control channel: JSON control; media there is dropped (lane only). */
  bool HandleParticipantControlFrame(const std::shared_ptr<HostSession>& session,
                                     const std::shared_ptr<HostParticipant>& part, const std::vector<uint8_t>& body) {
    if (body.empty()) {
      return true;
    }
    if (body[0] != '{') {
      metrics.dropped_control_channel.Inc();
      return true;
    }
    auto root = common::TryParseObject(BodyToJson(body));
    if (!root) {
      return true;
    }
    RepairPlan repair;
    uint32_t repair_stream = 0;
    uint16_t repair_channel = 0;
    {
      std::lock_guard lock(mu);
      if (auto newer = NewerWireVersion(*root, "v", kMediaRelaySeatWireVersion)) {
        // Attached: say so, and keep the participant (its media goes on; this message is not applied).
        if (part->channel) {
          SendRefusal(*part->channel, MediaRelayRefusal::BadVersion,
                      "unsupported media-relay version " + std::to_string(*newer), part->wire_version);
        }
        return true;
      }
      if (root->getString("op").value_or("") != "repair") {
        return HandleParticipantControl(session, part, *root);
      }
      repair_stream = static_cast<uint32_t>(root->getNonNegInt("stream_id").value_or(0));
      repair_channel = static_cast<uint16_t>(root->getNonNegInt("channel_id").value_or(0));
      repair = PlanRepairLocked(*session, *part, repair_stream, repair_channel, RepairSeqsFromJson(*root));
    }
    RunRepair(std::move(repair), repair_stream, repair_channel); // sends: not under `mu`
    return true;
  }

  /** A media frame on a participant's data lane. Must not be called with `mu` held (Fanout locks internally). */
  bool HandleParticipantMedia(const std::shared_ptr<HostSession>& session, const std::shared_ptr<HostParticipant>& part,
                              const std::vector<uint8_t>& body) {
    auto frame = DecodeMediaDataFrameHeader(body); // forwarded as it came: the payload is not copied
    if (!frame) {
      return true;
    }
    metrics.frames_received.Inc();
    metrics.bytes_received.Inc(body.size());
    if (!CarriesChannelOf(*part, frame->channel_id)) {
      metrics.dropped_not_carried.Inc();
      return true; // a channel this relay did not agree to carry for this participant
    }
    if (IsDataChannel(frame->channel_id)) {
      KeepDataFrame(*part, *frame, std::make_shared<const std::vector<uint8_t>>(body));
    }
    // A remote participant's streams are written only here, on the io lane (under `mu`, for the readers elsewhere):
    // this read needs no lock, and the lock is taken once per new stream, not per frame.
    if (!part->published.contains(frame->stream_id)) {
      std::lock_guard lock(mu);
      NotePublishedLocked(*session, *part, frame->stream_id);
    }
    Fanout(session, part, /*from_remote=*/true, *frame, body);
    return true;
  }

  static int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
  }

  /** A publisher's data frame into its window (TC009), to answer repairs. */
  void KeepDataFrame(HostParticipant& publisher, const MediaDataFrame& frame, MediaRelayDataWindow::Body body) {
    std::lock_guard lock(mu);
    publisher.data_window.Add(frame.stream_id, frame.channel_id, frame.seq, std::move(body), NowMs(), data_policy);
  }

  /** What a `repair` comes to: frames to send the asker, seqs to ask of the publisher. */
  struct RepairPlan {
    std::vector<MediaRelayDataWindow::Body> answers;
    std::shared_ptr<pp::amp::ChannelSession> asker_lane;
    FrameHandler asker_local;
    std::vector<uint32_t> ask;
    std::shared_ptr<pp::amp::ChannelSession> publisher_channel;
    std::function<void(uint16_t, std::vector<uint32_t>)> publisher_local;
    /** The publisher's control version (its attach's): the ask speaks it. */
    int publisher_version = kMediaRelayWireVersion;
  };

  /** Requires `mu`. A subscriber's `repair` (TC009): from the window, else asked of the stream's publisher. */
  RepairPlan PlanRepairLocked(const HostSession& session, const HostParticipant& asker, const uint32_t stream_id,
                              const uint16_t channel_id, const std::vector<uint32_t>& seqs) {
    RepairPlan plan;
    if (!IsDataChannel(channel_id) || !asker.subscriptions.contains(MediaRelaySubKey(stream_id, channel_id))) {
      return plan; // only a subscriber's own data channels
    }
    const HostParticipant* publisher = nullptr;
    for (const auto& part : session.participants) {
      if (part && part.get() != &asker && part->data_window.Publishes(stream_id) &&
          LinkedLocked(session, asker, *part, Clock::now())) {
        publisher = part.get();
        break;
      }
    }
    const int64_t now = NowMs();
    for (const uint32_t seq : seqs) {
      if (auto body = publisher ? publisher->data_window.Find(stream_id, channel_id, seq, now, data_policy) : nullptr) {
        plan.answers.push_back(std::move(body));
      } else {
        plan.ask.push_back(seq);
      }
    }
    metrics.repairs_answered.Inc(plan.answers.size());
    if (!plan.ask.empty() && publisher && (publisher->channel || publisher->local_on_repair)) {
      metrics.repairs_asked.Inc(plan.ask.size());
      plan.publisher_channel = publisher->channel;
      plan.publisher_local = publisher->local_on_repair;
      plan.publisher_version = publisher->wire_version;
    } else {
      metrics.repairs_missed.Inc(plan.ask.size());
      plan.ask.clear();
    }
    plan.asker_lane = asker.data_channel;
    plan.asker_local = asker.local_on_frame;
    return plan;
  }

  /** Carry out a RepairPlan: on the io lane, not under `mu`. */
  static void RunRepair(RepairPlan plan, const uint32_t stream_id, const uint16_t channel_id) {
    for (const auto& body : plan.answers) {
      if (plan.asker_local) {
        if (auto frame = DecodeMediaDataFrame(*body)) {
          plan.asker_local(*frame);
        }
      } else if (plan.asker_lane) {
        (void)plan.asker_lane->Send(std::span<const uint8_t>(*body), pp::amp::TrafficClass::Interactive,
                                    pp::amp::TrafficOrigin::Forwarded);
      }
    }
    if (plan.ask.empty()) {
      return;
    }
    if (plan.publisher_local) {
      plan.publisher_local(channel_id, plan.ask);
    } else if (plan.publisher_channel) {
      common::Object ask;
      ask.set("v", int64_t{plan.publisher_version});
      ask.set("op", "repair");
      ask.set("stream_id", int64_t{stream_id});
      ask.set("channel_id", int64_t{channel_id});
      ask.set("seqs", RepairSeqsToJson(plan.ask));
      (void)plan.publisher_channel->Send(JsonToBody(common::DumpJson(ask)));
    }
  }

  /**
   * Requires `mu`. The local participant joins (or creates) the session `name`: a keyed seat when `key_id` is set, else
   * an older one (refused where the session, or a new one, admits none). Never refused for room. Already in that
   * session as `local_peer_id`: the handler is swapped and a keyed seat moves to the key (forward only).
   */
  MediaRelayRoe<MediaRelayAttachResult> AttachLocalLocked(const std::string& name,
                                                          const std::optional<MediaRelayKeyId>& key_id,
                                                          const std::string& local_peer_id, FrameHandler on_frame) {
    if (!key_id && !AdmitsOlderSeatsLocked(name)) {
      return MediaRelayFailure::Of(MediaRelayErr::HopRefused, "older seats are not admitted");
    }
    if (local_part_ && local_session_ && local_session_->name == name && local_peer_id_ == local_peer_id &&
        static_cast<bool>(local_part_->keys) == key_id.has_value()) {
      local_part_->local_on_frame = std::move(on_frame);
      if (key_id && local_part_->keys->Key(*key_id, Clock::now(), key_grace) == MediaRelaySeatKeys::KeyResult::Moved) {
        RecomputeKeyExpiryLocked(*local_session_);
        SyncPublishersLocked(*local_session_);
      }
      MediaRelayAttachResult out;
      out.ok = true;
      out.session_token = local_session_->session_token;
      return out;
    }
    DetachLocalLocked();
    auto part = std::make_shared<HostParticipant>();
    part->peer_id = local_peer_id;
    part->local_on_frame = std::move(on_frame);
    part->wire_version = key_id ? kMediaRelaySeatWireVersion : kMediaRelayWireVersion;
    if (key_id) {
      part->keys.emplace(*key_id);
    }
    std::shared_ptr<HostSession> session;
    if (auto it = hosts_by_name.find(name); it != hosts_by_name.end()) {
      session = it->second;
    } else {
      session = std::make_shared<HostSession>();
      session->name = name;
      session->session_token = MakeSessionToken();
      hosts_by_name[name] = session;
      sessions_started.fetch_add(1, std::memory_order_relaxed);
    }
    ReadLegacyIfEmptyLocked(*session);
    if (!key_id && !session->legacy) {
      return MediaRelayFailure::Of(MediaRelayErr::HopRefused, "older seats are not admitted");
    }
    session->participants.erase(std::remove_if(session->participants.begin(), session->participants.end(),
                                               [&](const std::shared_ptr<HostParticipant>& p) {
                                                 return p && p->peer_id == part->peer_id && p->local_on_frame;
                                               }),
                                session->participants.end());
    session->participants.push_back(part);
    session->empty_since.reset();
    local_part_ = part;
    local_session_ = session;
    local_peer_id_ = local_peer_id;
    SyncPublishersLocked(*session);
    MediaRelayAttachResult out;
    out.ok = true;
    out.session_token = session->session_token;
    return out;
  }

  void RebindParticipantHandlers(const std::shared_ptr<HostSession>& session,
                                 const std::shared_ptr<HostParticipant>& part) {
    if (!part || !part->channel) {
      return;
    }
    part->channel->SetFrameHandler([this, session, part](Roe<std::vector<uint8_t>> frame) {
      if (!frame) {
        if (part->channel) {
          CloseQuietSlot(part->channel);
        }
        std::lock_guard lock(mu);
        EraseParticipantLocked(session, part.get());
        return false;
      }
      return HandleParticipantControlFrame(session, part, *frame);
    });
  }

  /** Sync host cleanup under `mu` (no PostIo with raw this — Stop lifetime). */
  void ClearHostsLocked() {
    for (auto& [_, host] : hosts_by_name) {
      if (!host) {
        continue;
      }
      for (auto& part : host->participants) {
        if (part && part->channel) {
          CloseQuietSlot(part->channel);
        }
      }
      host->participants.clear();
    }
    hosts_by_name.clear();
    quotes.Clear();
  }

  /** Requires `mu`. The group-call pressure this server sees (calls hosted, of
   * the limit), then the level. */
  ServiceLoad PublishLoadLocked() {
    ServiceLoadMonitor* monitor = load.load(std::memory_order_acquire);
    if (!monitor) {
      return ServiceLoad::Unknown;
    }
    monitor->SetPressure(MeshService::MediaRelay, "sessions",
                         static_cast<double>(hosts_by_name.size()) / static_cast<double>(max_sessions));
    return monitor->Level(MeshService::MediaRelay);
  }

  ServiceLoad LevelNow() const {
    ServiceLoadMonitor* monitor = load.load(std::memory_order_acquire);
    return monitor ? monitor->Level(MeshService::MediaRelay) : ServiceLoad::Unknown;
  }

  /** A refusal: its code for the client's logic, its text for logs, the node's
   * level (docs/ERRORS.md). */
  void Reject(pp::amp::ChannelSession& channel, MediaRelayAttachSm& sm, const MediaRelayRefusal refusal,
              const std::string& error, const MediaRelayAttachEvent ev) {
    SendRefusal(channel, refusal, error, sm.version);
    (void)sm.Apply(ev);
    channel.Close();
  }

  /** The refusal reply alone: the channel stays as it is. */
  /** `op`: the op refused, where the asker may have several waiting (an attached seat's `key`); else none. */
  void SendRefusal(pp::amp::ChannelSession& channel, const MediaRelayRefusal refusal, const std::string& error,
                   const int version, const char* op = nullptr) {
    common::Object err;
    err.set("v", int64_t{version});
    err.set("ok", false);
    if (op) {
      err.set("op", std::string(op));
    }
    if (const char* code = MediaRelayRefusalWire(refusal); *code != '\0') {
      err.set("code", std::string(code));
    }
    if (refusal == MediaRelayRefusal::BadVersion) {
      SetSupportedVersions(err, {kMediaRelayWireVersion, kMediaRelaySeatWireVersion});
    }
    err.set("error", error);
    SetLoadFields(err, LevelNow(), load.load(std::memory_order_acquire));
    channel.Send(JsonToBody(common::DumpJson(err)));
  }

  /**
   * Requires `mu`. The remote participant `peer_id` attached here: its newest attach (by attach_seq, whatever session
   * it is in). An older one may still be here while its control channel's close is on the way (Amp keeps no order
   * across a link's channels): the peer opens its data lane only after its newest attach was answered.
   */
  bool FindParticipantByPeer(const std::string& peer_id, std::shared_ptr<HostSession>& host,
                             std::shared_ptr<HostParticipant>& part) {
    bool found = false;
    for (auto& [name_key, host_session] : hosts_by_name) {
      (void)name_key;
      for (const auto& candidate : host_session->participants) {
        if (candidate && !candidate->local_on_frame && candidate->peer_id == peer_id &&
            (!found || candidate->attach_seq > part->attach_seq)) {
          host = host_session;
          part = candidate;
          found = true;
        }
      }
    }
    return found;
  }

  /** How often a participant's lane is asked whether its link is congested. */
  static constexpr int64_t kCongestionLookMs = 200;

  /** Requires `mu`. Whether `part`'s lane rides a congested link (Amp's SendBudget), looked at most every 200 ms. */
  bool LaneCongestedLocked(HostParticipant& part) {
    if (!runtime || !part.lane_link.valid()) {
      return false;
    }
    const int64_t now = runtime->NowMs();
    if (part.congestion_looked_ms < 0 || now - part.congestion_looked_ms >= kCongestionLookMs) {
      const auto budget = runtime->SendBudget(part.lane_link);
      part.lane_congested = budget && budget->congested;
      part.congestion_looked_ms = now;
    }
    return part.lane_congested;
  }

  /** Requires `mu`. Whether `channel_id` is the lowest video level of `stream_id` that `part` subscribed to. */
  static bool LowestSubscribedLevel(const HostParticipant& part, const uint32_t stream_id, const uint16_t channel_id) {
    for (const uint64_t key : part.subscriptions) {
      const auto stream = static_cast<uint32_t>(key >> 16);
      const auto channel = static_cast<uint16_t>(key & 0xFFFF);
      if (stream == stream_id && IsVideoChannel(channel) && channel < channel_id) {
        return false; // a lower level of the same stream is subscribed
      }
    }
    return true;
  }

  /** A data lane ended: its participant's media goes back to the control
   * channel. Posted (it can end under `mu`). */
  void ForgetDataChannel(std::shared_ptr<pp::amp::ChannelSession> channel) {
    if (!runtime || !channel) {
      return;
    }
    lifetime.Post([rt = runtime](std::function<void()> t) { rt->PostToIo(std::move(t)); },
                  [this, channel = std::move(channel)] {
                    std::lock_guard lock(mu);
                    for (auto& [name_key, host_session] : hosts_by_name) {
                      (void)name_key;
                      for (const auto& part : host_session->participants) {
                        if (part && part->data_channel == channel) {
                          part->data_channel.reset();
                        }
                      }
                    }
                  });
  }

  /**
   * A participant opened its data lane: bound to it at once (a viewer only
   * receives, so it may never send on it), and again on each frame (it may open
   * the lane before its attach is recorded). Media only: control stays on the
   * participant's control channel.
   */
  void HandleInboundDataChannel(pp::amp::LinkHandle handle, const std::string& remote_peer_id,
                                const uint32_t channel_id) {
    if (stopped.load(std::memory_order_acquire) || remote_peer_id.empty()) {
      return;
    }
    if (reset_lanes_for_test.load(std::memory_order_relaxed) > 0) {
      reset_lanes_for_test.fetch_sub(1, std::memory_order_relaxed);
      if (auto lane = runtime->BindChannel(handle, channel_id, pp::amp::MediaRelayDataChannelPolicy(), {})) {
        lane->Reset();
      }
      return;
    }
    auto channel_holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
    *channel_holder = runtime->BindChannel(
        handle, channel_id, pp::amp::MediaRelayDataChannelPolicy(),
        [this, channel_holder, remote_peer_id, handle](Roe<std::vector<uint8_t>> frame) {
          auto channel = *channel_holder;
          if (!channel || !frame || stopped.load(std::memory_order_acquire)) {
            return false;
          }
          if (frame->empty() || frame->front() == '{') {
            return true;
          }
          std::shared_ptr<HostSession> host;
          std::shared_ptr<HostParticipant> part;
          {
            std::lock_guard lock(mu);
            if (!FindParticipantByPeer(remote_peer_id, host, part)) {
              metrics.dropped_not_attached.Inc();
              return true;
            }
            part->data_channel = channel;
            part->lane_link = handle;
          }
          metrics.frames_data_lane.Inc();
          return HandleParticipantMedia(host, part, *frame);
        },
        [forget = lifetime.Bind(
             [this](std::shared_ptr<pp::amp::ChannelSession> channel) { ForgetDataChannel(std::move(channel)); }),
         channel_holder](const auto& /*end*/) {
          forget(*channel_holder);
          channel_holder->reset();
        });
    std::lock_guard lock(mu);
    std::shared_ptr<HostSession> host;
    std::shared_ptr<HostParticipant> part;
    if (*channel_holder && FindParticipantByPeer(remote_peer_id, host, part)) {
      part->data_channel = *channel_holder;
      part->lane_link = handle;
    }
  }

  bool FindParticipantByChannel(const pp::amp::ChannelSession* channel, std::shared_ptr<HostSession>& host,
                                std::shared_ptr<HostParticipant>& part) {
    for (auto& [name_key, host_session] : hosts_by_name) {
      (void)name_key;
      for (const auto& candidate : host_session->participants) {
        if (candidate && candidate->channel.get() == channel) {
          host = host_session;
          part = candidate;
          return true;
        }
      }
    }
    return false;
  }

  /**
   * A participant that negotiated levels sends audio and video of those levels only — any
   * other channel (another level, a reserved kind) is dropped at ingest. Without a negotiation (a
   * call's hop) every channel passes. Reads the attach-time levels, fixed before the participant is
   * published (no `mu`).
   */
  static bool CarriesChannelOf(const HostParticipant& part, const uint16_t channel_id) {
    if (!part.video_levels) {
      return true;
    }
    if (IsAudioChannel(channel_id)) {
      return true;
    }
    if (IsDataChannel(channel_id)) {
      return part.data;
    }
    if (!IsVideoChannel(channel_id)) {
      return false;
    }
    const uint8_t level = VideoLevelOf(channel_id);
    return std::find(part.video_levels->begin(), part.video_levels->end(), level) != part.video_levels->end();
  }

  /**
   * The session a control message names, as its name's wire text: a v2 message's `name` (base64url of 16 bytes); a v1
   * message's `call_id`, named here under this relay's PeerId as a v2 seat of the same session names it. Empty when
   * missing or unreadable.
   */
  std::string SessionNameOf(const common::Object& root, const int version) const {
    if (version >= kMediaRelaySeatWireVersion) {
      auto name = MediaRelayNameFromText(root.getString("name").value_or(""));
      return name ? MediaRelayNameText(*name) : std::string();
    }
    const std::string call_id = root.getString("call_id").value_or("");
    if (call_id.empty() || !runtime) {
      return {};
    }
    auto name = MediaRelayNameAt(call_id, runtime->LocalPeerId());
    return name ? MediaRelayNameText(*name) : std::string();
  }

  /**
   * Requires `mu`. Whether an older seat (v1) may join the session `name`: the answer of a session with seats, else
   * this relay's setting (a session kept empty through its grace has no answer of its own: MEDIA_FRAMES, "until it is
   * empty").
   */
  bool AdmitsOlderSeatsLocked(const std::string& name) const {
    const auto it = hosts_by_name.find(name);
    return it != hosts_by_name.end() && it->second && !it->second->participants.empty() ? it->second->legacy
                                                                                        : legacy_attach;
  }

  /** Requires `mu`. A seat is about to join `session`: if it is empty, the setting is read again for it. */
  void ReadLegacyIfEmptyLocked(HostSession& session) const {
    if (session.participants.empty()) {
      session.legacy = legacy_attach;
    }
  }

  /** Requires `mu`. */
  bool HandleQuote(pp::amp::ChannelSession& channel, MediaRelayAttachSm& sm, const common::Object& root,
                   const MediaRelayOpAdmitContext& admit) {
    const auto decision = DecideMediaRelayOpAdmit(admit);
    if (decision != MediaRelayOpAdmitDecision::Allow) {
      metrics.quotes_refused_admission.Inc();
      if (decision == MediaRelayOpAdmitDecision::RefuseStranger) {
        Reject(channel, sm, MediaRelayRefusal::Refused, "prefer contacts: stranger refused",
               MediaRelayAttachEvent::AdmitFail);
      } else {
        Reject(channel, sm, MediaRelayRefusal::NotReady, "media-relay not ready", MediaRelayAttachEvent::AdmitFail);
      }
      return false;
    }
    MediaRelayQuoteRequest req;
    req.session_id = SessionNameOf(root, sm.version);
    if (req.session_id.empty()) {
      metrics.quotes_refused_admission.Inc();
      Reject(channel, sm, MediaRelayRefusal::BadRequest,
             sm.version >= kMediaRelaySeatWireVersion ? "quote: name does not read" : "quote: missing call_id",
             MediaRelayAttachEvent::AdmitFail);
      return false;
    }
    if (sm.version < kMediaRelaySeatWireVersion && !AdmitsOlderSeatsLocked(req.session_id)) {
      metrics.quotes_refused_admission.Inc();
      Reject(channel, sm, MediaRelayRefusal::Refused, "older seats are not admitted", MediaRelayAttachEvent::AdmitFail);
      return false;
    }
    req.participants = static_cast<int>(root.getNonNegInt("participants").value_or(1));
    req.want_up_bps = root.getIf<int64_t>("want_up_bps").value_or(0);
    req.want_down_bps = root.getIf<int64_t>("want_down_bps").value_or(0);
    req.video_levels = VideoLevelsFromJson(root, "video_levels");
    req.video_parallel = static_cast<int>(root.getNonNegInt("video_parallel").value_or(1));
    req.data = root.getIf<bool>("data").value_or(false);
    req.publishers = root.getIf<bool>("publishers").value_or(false);
    sm.call_id = req.session_id;
    auto carried = ChooseCarriedVideoLevels({req.video_levels, req.video_parallel}, video_policy);
    if (!carried) {
      metrics.quotes_refused_video_level.Inc();
      Reject(channel, sm, MediaRelayRefusal::BadRequest, carried.error().message, MediaRelayAttachEvent::AdmitFail);
      return false;
    }
    // Full or draining: no new call here (one it hosts still takes its members
    // — refusing them would split it).
    if (const ServiceLoad level = PublishLoadLocked();
        ServiceLoadRefusesNew(level) && !hosts_by_name.contains(req.session_id)) {
      metrics.quotes_refused_busy.Inc();
      Reject(channel, sm, MediaRelayRefusal::Busy, std::string("media-relay busy: ") + ServiceLoadWire(level),
             MediaRelayAttachEvent::AdmitFail);
      return false;
    }
    // The host's terms, or this quote's (its hook: on the lane, never blocking, never calling the mesh).
    MediaRelayTerms quote_terms = terms;
    if (quote_hook) {
      MediaRelayQuoteContext context{sm.remote, req.session_id, req.participants, req.want_up_bps, req.want_down_bps};
      if (auto own = quote_hook(context)) {
        quote_terms = *own;
      }
    }
    auto q = BuildMediaRelayQuote(req, quote_terms);
    q.video_levels = *carried;
    q.data = req.data && data_policy.carry;
    q.publishers = req.publishers;
    if (!quotes.Add(q, req.session_id, sm.remote, Clock::now())) {
      metrics.quotes_refused_busy.Inc();
      Reject(channel, sm, MediaRelayRefusal::Busy, "media-relay busy", MediaRelayAttachEvent::AdmitFail);
      return false;
    }
    metrics.quotes_issued.Inc();
    common::Object quote_resp;
    quote_resp.set("v", int64_t{sm.version});
    quote_resp.set("ok", true);
    quote_resp.set("op", "quote");
    quote_resp.set("quote_id", q.quote_id);
    quote_resp.set("A_up", q.a_up_bps);
    quote_resp.set("A_down", q.a_down_bps);
    quote_resp.set("B_up", q.b_up_bps);
    quote_resp.set("B_down", q.b_down_bps);
    quote_resp.set("mode", q.pricing_mode);
    quote_resp.set("rate", q.rate);
    quote_resp.set("ceiling_bytes", q.ceiling_bytes);
    quote_resp.set("ceiling_amount", q.ceiling_amount);
    quote_resp.set("video_levels", VideoLevelsToJson(q.video_levels));
    if (q.data) {
      quote_resp.set("data", true); // its data channels are carried (an older client reads no such field)
    }
    if (q.publishers) {
      quote_resp.set("publishers", true); // it hears who publishes (a client that did not offer it hears nothing)
    }
    SetLoadFields(quote_resp, LevelNow(), load.load(std::memory_order_acquire));
    channel.Send(JsonToBody(common::DumpJson(quote_resp)));
    (void)sm.Apply(MediaRelayAttachEvent::OpQuote);
    return true;
  }

  /** Requires `mu`. */
  bool HandleAccept(pp::amp::ChannelSession& channel, MediaRelayAttachSm& sm, const common::Object& root,
                    MediaRelayOpAdmitContext admit) {
    if (sm.phase != MediaRelayAttachPhase::Control && sm.phase != MediaRelayAttachPhase::Quoted) {
      Reject(channel, sm, MediaRelayRefusal::BadRequest, "accept not allowed in phase",
             MediaRelayAttachEvent::OpAccept);
      return false;
    }
    const std::string quote_id = root.getString("quote_id").value_or("");
    const auto now = Clock::now();
    const MediaRelayQuoteBook::Entry* pending = quotes.Find(quote_id, now);
    if (!pending) {
      Reject(channel, sm, MediaRelayRefusal::UnknownQuote, "unknown quote", MediaRelayAttachEvent::AttachFail);
      return false;
    }
    // Admit before consuming: a refused accept leaves the quote for a retry to be refused the same way.
    admit.call_id = pending->call_id;
    admit.session_exists_for_call = hosts_by_name.contains(admit.call_id);
    if (DecideMediaRelayOpAdmit(admit) != MediaRelayOpAdmitDecision::Allow) {
      Reject(channel, sm, MediaRelayRefusal::Refused, "prefer contacts: stranger refused",
             MediaRelayAttachEvent::AdmitFail);
      return false;
    }
    sm.call_id = pending->call_id;
    sm.video_levels = pending->quote.video_levels;
    sm.data = pending->quote.data;
    sm.publishers = pending->quote.publishers;
    quotes.Take(quote_id, now);
    sm.accepted_quote_id = quote_id;
    sm.session_token = MakeSessionToken();
    common::Object accept_resp;
    accept_resp.set("v", int64_t{sm.version});
    accept_resp.set("ok", true);
    accept_resp.set("op", "accept");
    accept_resp.set("session_token", sm.session_token);
    accept_resp.set("quote_id", sm.accepted_quote_id);
    SetLoadFields(accept_resp, LevelNow(), load.load(std::memory_order_acquire));
    channel.Send(JsonToBody(common::DumpJson(accept_resp)));
    (void)sm.Apply(MediaRelayAttachEvent::OpAccept);
    return true;
  }

  /** Requires `mu`. */
  bool HandleAttach(const std::shared_ptr<pp::amp::ChannelSession>& channel, MediaRelayAttachSm& sm,
                    const common::Object& root, MediaRelayOpAdmitContext admit) {
    if (!sm.Apply(MediaRelayAttachEvent::OpAttach)) {
      metrics.attaches_refused.Inc();
      Reject(*channel, sm, MediaRelayRefusal::BadRequest, "attach not allowed in phase",
             MediaRelayAttachEvent::OpAttach);
      return false;
    }
    const std::string token = root.getString("session_token").value_or("");
    const bool seat = sm.version >= kMediaRelaySeatWireVersion; // a keyed seat (v2); else an older one (v1)
    const std::string quoted = sm.call_id;                      // the accepted quote's session, if any
    const std::string name = SessionNameOf(root, sm.version);
    sm.call_id = name;
    if (token.empty() || name.empty()) {
      metrics.attaches_refused.Inc();
      Reject(*channel, sm, MediaRelayRefusal::BadRequest,
             seat ? "missing session_token or name" : "missing session_token or call_id",
             MediaRelayAttachEvent::AttachFail);
      return false;
    }
    if (sm.session_token.empty() || token != sm.session_token) {
      metrics.attaches_refused.Inc();
      Reject(*channel, sm, MediaRelayRefusal::AuthFailed, "session_token is not this channel's",
             MediaRelayAttachEvent::AttachFail);
      return false;
    }
    std::optional<MediaRelayKeyId> key_id;
    if (seat) {
      if (!quoted.empty() && quoted != name) {
        metrics.attaches_refused.Inc();
        Reject(*channel, sm, MediaRelayRefusal::BadRequest, "attach: name is not the quote's",
               MediaRelayAttachEvent::AttachFail);
        return false;
      }
      auto seat_key = MediaRelaySeatKeyFromText(root.getString("seat_key").value_or(""));
      if (!seat_key) {
        metrics.attaches_refused.Inc();
        Reject(*channel, sm, MediaRelayRefusal::BadRequest, "attach: seat_key does not read",
               MediaRelayAttachEvent::AttachFail);
        return false;
      }
      key_id = MediaRelayKeyIdOf(*seat_key); // the relay keeps the id, never the key
    } else {
      const std::string call_id = root.getString("call_id").value_or("");
      if (!MediaRelayAuthStubOk(root.getString("auth").value_or(""), call_id)) {
        metrics.attaches_refused.Inc();
        Reject(*channel, sm, MediaRelayRefusal::AuthFailed, "auth failed", MediaRelayAttachEvent::AttachFail);
        return false;
      }
      if (!AdmitsOlderSeatsLocked(name)) {
        metrics.attaches_refused.Inc();
        Reject(*channel, sm, MediaRelayRefusal::Refused, "older seats are not admitted",
               MediaRelayAttachEvent::AttachFail);
        return false;
      }
    }
    admit.call_id = name;
    admit.session_exists_for_call = hosts_by_name.contains(name);
    if (DecideMediaRelayOpAdmit(admit) != MediaRelayOpAdmitDecision::Allow) {
      metrics.attaches_refused.Inc();
      Reject(*channel, sm, MediaRelayRefusal::Refused, "prefer contacts: stranger refused",
             MediaRelayAttachEvent::AdmitFail);
      return false;
    }
    std::shared_ptr<HostSession> host = hosts_by_name.contains(name) ? hosts_by_name[name] : nullptr;
    if (const ServiceLoad level = PublishLoadLocked(); !host && ServiceLoadRefusesNew(level)) {
      metrics.attaches_refused.Inc();
      Reject(*channel, sm, MediaRelayRefusal::Busy, std::string("relay busy: ") + ServiceLoadWire(level),
             MediaRelayAttachEvent::AttachFail);
      return false;
    }
    if (!host && !MediaRelayCanOpenHostSession(hosts_by_name.size(), max_sessions)) {
      metrics.attaches_refused.Inc();
      Reject(*channel, sm, MediaRelayRefusal::Busy, "relay busy: too many sessions", MediaRelayAttachEvent::AttachFail);
      return false;
    }
    // Room (MEDIA_FRAMES § Keys and links): a peer holds two seats under a name, a third replacing its oldest; a name
    // holds 4 × P seats; a key current for seats of P peers takes no further peer.
    std::shared_ptr<HostParticipant> replaced;
    if (host) {
      size_t own = 0;
      for (const auto& p : host->participants) {
        if (p && !p->local_on_frame && p->peer_id == sm.remote) {
          ++own;
          if (!replaced || p->attach_seq < replaced->attach_seq) {
            replaced = p;
          }
        }
      }
      if (own < kMediaRelaySeatsPerPeer) {
        replaced.reset();
      }
      // A session admitting older seats links every seat to every other: it holds P seats, as v1's sessions did.
      const size_t room = host->legacy ? std::min(seats_per_name, peers_per_key) : seats_per_name;
      if (host->participants.size() - (replaced ? 1 : 0) >= room) {
        metrics.attaches_refused.Inc();
        Reject(*channel, sm, MediaRelayRefusal::Busy, "relay busy: session full", MediaRelayAttachEvent::AttachFail);
        return false;
      }
      if (key_id && KeyFullLocked(*host, *key_id, sm.remote)) {
        metrics.attaches_refused.Inc();
        Reject(*channel, sm, MediaRelayRefusal::KeyFull, "relay: this key seats as many peers as it takes",
               MediaRelayAttachEvent::AttachFail);
        return false;
      }
    }
    if (!host) {
      host = std::make_shared<HostSession>();
      host->name = name;
      host->session_token = token;
      hosts_by_name[name] = host;
      sessions_started.fetch_add(1, std::memory_order_relaxed);
    }
    ReadLegacyIfEmptyLocked(*host); // read at its first seat, kept until it is empty
    if (replaced) {
      if (replaced->channel) {
        CloseQuietSlot(replaced->channel);
      }
      EraseParticipantLocked(host, replaced.get());
    }
    auto part = std::make_shared<HostParticipant>();
    part->peer_id = sm.remote;
    part->channel = channel;
    part->video_levels = sm.video_levels;
    part->data = sm.data;
    part->publishers = sm.publishers;
    part->attach_seq = ++attaches_so_far; // under `mu`
    part->wire_version = sm.version;
    if (key_id) {
      part->keys.emplace(*key_id);
    }
    host->participants.push_back(part);
    host->empty_since.reset();
    metrics.attaches_ok.Inc();
    PostIo([this, host, part] { RebindParticipantHandlers(host, part); });
    SendAck(*channel, "attach", sm.version);
    AnnounceAllToLocked(*host, *part); // after the attach reply: posted
    (void)sm.Apply(MediaRelayAttachEvent::AttachOk);
    return true;
  }

  /**
   * Requires `mu`. Whether `key_id` is current for seats of P different peers of `session` other than `peer`: then it
   * takes no further peer. The relay's own host is never refused for room (its seat is not asked).
   */
  bool KeyFullLocked(const HostSession& session, const MediaRelayKeyId& key_id, const std::string& peer) const {
    std::unordered_set<std::string> peers;
    for (const auto& p : session.participants) {
      if (p && p->keys && p->keys->Current() == key_id) {
        if (p->peer_id == peer) {
          return false; // a peer already seated on the key is no further peer
        }
        peers.insert(p->peer_id);
      }
    }
    return peers.size() >= peers_per_key;
  }

  /** Control JSON on an inbound channel: quote → accept → attach, then participant control. */
  bool HandleInboundControl(const std::shared_ptr<pp::amp::ChannelSession>& channel, MediaRelayAttachSm& sm,
                            const std::vector<uint8_t>& frame) {
    auto root = common::TryParseObject(BodyToJson(frame));
    if (!root) {
      Reject(*channel, sm, MediaRelayRefusal::BadRequest, "invalid media-relay json", MediaRelayAttachEvent::Cancel);
      return false;
    }
    std::lock_guard lock(mu);
    // The version first, before the op: a newer message is named, not misread.
    if (auto newer = NewerWireVersion(*root, "v", kMediaRelaySeatWireVersion)) {
      const std::string text = "unsupported media-relay version " + std::to_string(*newer);
      if (sm.phase == MediaRelayAttachPhase::Attached) {
        SendRefusal(*channel, MediaRelayRefusal::BadVersion, text, sm.version); // attached: kept, as after the rebind
        return true;
      }
      Reject(*channel, sm, MediaRelayRefusal::BadVersion, text, MediaRelayAttachEvent::Cancel);
      return false;
    }
    if (sm.phase != MediaRelayAttachPhase::Attached) {
      // What it speaks until attached: the version of its last message (v1 when it says none).
      sm.version = root->getNonNegInt("v").value_or(kMediaRelayWireVersion) >= kMediaRelaySeatWireVersion
                       ? kMediaRelaySeatWireVersion
                       : kMediaRelayWireVersion;
    }
    const std::string op = root->getString("op").value_or("");
    MediaRelayOpAdmitContext admit;
    admit.service_started = started.load(std::memory_order_acquire) && serve_inbound.load(std::memory_order_acquire);
    admit.stopping = stopped.load(std::memory_order_acquire);
    admit.dialer_peer_id = sm.remote;
    admit.op = op;
    admit.call_id = SessionNameOf(*root, sm.version);
    if (admit.call_id.empty()) {
      admit.call_id = sm.call_id;
    }
    admit.session_exists_for_call = !admit.call_id.empty() && hosts_by_name.contains(admit.call_id);
    admit.serve_scope_mask = admission.serve_scope_mask;
    admit.contact_peer_ids = admission.contact_peer_ids;
    admit.strangers = admission.strangers;
    admit.unreachable = unreachable && unreachable();

    if (op == "quote") {
      return HandleQuote(*channel, sm, *root, admit);
    }
    if (op == "accept") {
      return HandleAccept(*channel, sm, *root, std::move(admit));
    }
    if (op == "attach") {
      return HandleAttach(channel, sm, *root, std::move(admit));
    }
    if (sm.phase == MediaRelayAttachPhase::Attached) {
      std::shared_ptr<HostSession> host;
      std::shared_ptr<HostParticipant> part;
      if (FindParticipantByChannel(channel.get(), host, part)) {
        return HandleParticipantControl(host, part, *root);
      }
    }
    Reject(*channel, sm, MediaRelayRefusal::BadRequest, "unsupported op", MediaRelayAttachEvent::OpUnsupported);
    return false;
  }

  void HandleInboundChannel(pp::amp::LinkHandle handle, const std::string& remote_peer_id, const uint32_t channel_id) {
    if (stopped.load(std::memory_order_acquire) || remote_peer_id.empty()) {
      return;
    }
    auto channel_holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
    auto sm = std::make_shared<MediaRelayAttachSm>();
    sm->remote = remote_peer_id;
    (void)sm->Apply(MediaRelayAttachEvent::StreamOpened);

    *channel_holder = runtime->BindChannel(
        handle, channel_id, pp::amp::MediaRelayClientChannelPolicy(),
        [this, channel_holder, sm](Roe<std::vector<uint8_t>> frame) {
          auto channel = *channel_holder;
          if (!channel || !frame || stopped.load(std::memory_order_acquire)) {
            return false;
          }
          if (frame->empty()) {
            return true;
          }
          if (frame->front() != '{') {
            metrics.dropped_control_channel.Inc(); // media rides the data lane only
            return true;
          }
          return HandleInboundControl(channel, *sm, *frame);
        },
        // The handler (owned by the channel) captures this holder, which owns the channel: drop the
        // holder's reference when the channel ends, or every served session leaks (LeakSanitizer).
        // An attached participant on this channel is released too (ReleaseParticipantOf). The
        // callback can fire after this server is freed (MeshHost::Stop frees L4 before Amp tears
        // down channels still mid-handshake): reach Impl only through the lifetime token, which
        // outlives it and goes dead in Stop.
        [release = lifetime.Bind(
             [this](std::shared_ptr<pp::amp::ChannelSession> channel) { ReleaseParticipantOf(std::move(channel)); }),
         channel_holder](const auto& /*end*/) {
          release(*channel_holder);
          channel_holder->reset();
        });
  }
};

MediaRelayServer::MediaRelayServer(pp::amp::AmpRuntime& runtime, MetricsRegistry& metrics)
    : impl_(std::make_unique<Impl>(metrics)), runtime_(runtime) {
  impl_->runtime = &runtime_;
}

void MediaRelayServer::SetEmptySessionGraceForTest(const std::chrono::milliseconds grace) {
  std::lock_guard lock(impl_->mu);
  impl_->empty_session_grace = grace;
}

void MediaRelayServer::SetResetDataLanesForTest(const int count) {
  impl_->reset_lanes_for_test.store(count, std::memory_order_relaxed);
}

MediaRelayServer::~MediaRelayServer() {
  Stop();
}

void MediaRelayServer::Start() {
  if (impl_->started.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  impl_->stopped.store(false, std::memory_order_release);
  auto tick = impl_->lifetime.Bind([impl = impl_.get()](std::chrono::milliseconds* due) { *due = impl->Tick(); });
  impl_->io_tick_id = runtime_.AddIoDueTick([tick = std::move(tick)] {
    auto due = pp::amp::AmpRuntime::kIoTickIdle; // stopped: nothing due
    tick(&due);
    return due;
  });
  runtime_.SetProtocolHandler(
      kMediaRelayProtocolId,
      impl_->lifetime.Bind(
          [impl = impl_.get()](pp::amp::LinkHandle handle, const std::string& remote_peer_id, const uint32_t ch) {
            impl->HandleInboundChannel(handle, remote_peer_id, ch);
          }));
  runtime_.SetProtocolHandler(
      kMediaRelayDataProtocolId,
      impl_->lifetime.Bind(
          [impl = impl_.get()](pp::amp::LinkHandle handle, const std::string& remote_peer_id, const uint32_t ch) {
            impl->HandleInboundDataChannel(handle, remote_peer_id, ch);
          }));
}

void MediaRelayServer::Stop() {
  // Idempotent: the destructor Stops again, possibly after MeshHost::Stop freed the runtime.
  if (!impl_->started.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  impl_->stopped.store(true, std::memory_order_release);
  runtime_.RemoveIoTick(impl_->io_tick_id);
  impl_->io_tick_id = 0;
  runtime_.RemoveProtocolHandler(kMediaRelayProtocolId);
  runtime_.RemoveProtocolHandler(kMediaRelayDataProtocolId);
  AbortInflight();
  impl_->lifetime.Invalidate();
}

bool MediaRelayServer::IsStarted() const {
  return impl_->started.load(std::memory_order_acquire);
}

void MediaRelayServer::SetServeInbound(const bool serve) {
  if (impl_->serve_inbound.exchange(serve, std::memory_order_acq_rel) == serve) {
    return; // no change: nothing to tell
  }
  std::function<void()> on_changed;
  {
    std::lock_guard lock(impl_->mu);
    on_changed = impl_->on_serve_changed;
  }
  if (impl_->runtime && on_changed) {
    impl_->runtime->PostToIo(std::move(on_changed)); // not under `mu`: the hook may read this server
  }
}

void MediaRelayServer::SetOnServeChanged(std::function<void()> on_changed) {
  std::lock_guard lock(impl_->mu);
  impl_->on_serve_changed = std::move(on_changed);
}

bool MediaRelayServer::ServeInbound() const {
  return impl_->serve_inbound.load(std::memory_order_acquire);
}

MediaRelayRuntimeStats MediaRelayServer::RuntimeStats() const {
  MediaRelayRuntimeStats stats;
  stats.bytes_relayed = impl_->relayed_bytes.load(std::memory_order_relaxed);
  stats.sessions_started_total = impl_->sessions_started.load(std::memory_order_relaxed);
  std::lock_guard lock(impl_->mu);
  for (const auto& [name, host] : impl_->hosts_by_name) {
    if (host && !host->participants.empty()) {
      ++stats.active_sessions;
      stats.active_participants += host->participants.size();
      for (const auto& part : host->participants) {
        stats.data_lane_participants += part && part->data_channel ? 1 : 0;
      }
    }
  }
  return stats;
}

void MediaRelayServer::SetLoadMonitor(ServiceLoadMonitor* monitor) {
  impl_->load.store(monitor, std::memory_order_release);
}

void MediaRelayServer::SetMaxSessions(const size_t max_sessions) {
  if (max_sessions > 0) {
    std::lock_guard lock(impl_->mu);
    impl_->max_sessions = max_sessions;
  }
}

void MediaRelayServer::SetVideoPolicy(MediaRelayVideoPolicy policy) {
  std::lock_guard lock(impl_->mu);
  impl_->video_policy = std::move(policy);
}

void MediaRelayServer::SetAdmissionPolicy(MediaRelayAdmissionPolicy policy) {
  std::lock_guard lock(impl_->mu);
  impl_->admission = std::move(policy);
}

void MediaRelayServer::SetTerms(MediaRelayTerms terms) {
  std::lock_guard lock(impl_->mu);
  impl_->terms = terms;
}

void MediaRelayServer::SetQuoteHook(MediaRelayQuoteHook hook) {
  std::lock_guard lock(impl_->mu);
  impl_->quote_hook = std::move(hook);
}

void MediaRelayServer::SetUnreachable(std::function<bool()> unreachable) {
  std::lock_guard lock(impl_->mu);
  impl_->unreachable = std::move(unreachable);
}

void MediaRelayServer::AbortInflight() {
  pp::amp::IoLaneMutex::SetupScope teardown; // Leave / shutdown: may wait off the lane (#816)
  // Strand before mu (IO callbacks hold the strand); see CircuitClientCoordinator::AbortInflight.
  runtime_.WithIoLock([&]() {
    std::lock_guard lock(impl_->mu);
    impl_->DetachLocalLocked();
    impl_->ClearHostsLocked();
  });
  // Poison already-queued PostIo(self) work; new posts after this capture a fresh snap.
  impl_->deferred.Invalidate();
}

MediaRelayRoe<MediaRelayAttachResult> MediaRelayServer::AttachLocal(const std::string& call_id,
                                                                    const std::string& local_peer_id,
                                                                    FrameHandler on_frame) {
  if (call_id.empty()) {
    return MediaRelayFailure::Of(MediaRelayErr::BadRequest, "missing call_id");
  }
  if (local_peer_id.empty()) {
    return MediaRelayFailure::Of(MediaRelayErr::NotStarted, "amp media-relay: missing local peer id");
  }
  auto name = MediaRelayNameAt(call_id, local_peer_id); // named here, as a remote older seat's is
  if (!name) {
    return MediaRelayFailure::Of(MediaRelayErr::BadRequest, name.error().message);
  }
  std::lock_guard lock(impl_->mu);
  return impl_->AttachLocalLocked(MediaRelayNameText(*name), std::nullopt, local_peer_id, std::move(on_frame));
}

MediaRelayRoe<MediaRelayAttachResult> MediaRelayServer::AttachLocalSeat(const MediaRelayName& name,
                                                                        const MediaRelaySeatKey& seat_key,
                                                                        const std::string& local_peer_id,
                                                                        FrameHandler on_frame) {
  if (local_peer_id.empty()) {
    return MediaRelayFailure::Of(MediaRelayErr::NotStarted, "amp media-relay: missing local peer id");
  }
  if (!seat_key.IsSet()) {
    return MediaRelayFailure::Of(MediaRelayErr::BadRequest, "missing seat key");
  }
  std::lock_guard lock(impl_->mu);
  return impl_->AttachLocalLocked(MediaRelayNameText(name), MediaRelayKeyIdOf(seat_key), local_peer_id,
                                  std::move(on_frame));
}

std::optional<MediaRelaySeatKeys::KeyResult> MediaRelayServer::RekeyLocal(const MediaRelayName& name,
                                                                          const MediaRelaySeatKey& seat_key) {
  if (!seat_key.IsSet()) {
    return std::nullopt;
  }
  std::lock_guard lock(impl_->mu);
  auto& part = impl_->local_part_;
  auto& session = impl_->local_session_;
  if (!part || !session || !part->keys || session->name != MediaRelayNameText(name)) {
    return std::nullopt;
  }
  const auto result = part->keys->Key(MediaRelayKeyIdOf(seat_key), std::chrono::steady_clock::now(), impl_->key_grace);
  if (result == MediaRelaySeatKeys::KeyResult::Moved) {
    Impl::RecomputeKeyExpiryLocked(*session);
    impl_->SyncPublishersLocked(*session);
  }
  return result;
}

bool MediaRelayServer::LocalAttachedTo(const std::string& call_id, const std::string& local_peer_id) const {
  auto name = MediaRelayNameAt(call_id, local_peer_id);
  return name && LocalSeatedAt(*name, local_peer_id);
}

bool MediaRelayServer::LocalSeatedAt(const MediaRelayName& name, const std::string& local_peer_id) const {
  std::lock_guard lock(impl_->mu);
  return impl_->local_part_ && impl_->local_session_ && impl_->local_session_->name == MediaRelayNameText(name) &&
         impl_->local_peer_id_ == local_peer_id;
}

void MediaRelayServer::SetLegacyAttach(const bool admit) {
  std::lock_guard lock(impl_->mu);
  impl_->legacy_attach = admit;
}

void MediaRelayServer::SetKeyGraceForTest(const std::chrono::milliseconds grace) {
  std::lock_guard lock(impl_->mu);
  impl_->key_grace = grace;
}

void MediaRelayServer::SetHoldKeyAnswersForTest(const bool hold) {
  std::lock_guard lock(impl_->mu);
  impl_->hold_key_answers = hold;
}

bool MediaRelayServer::ReleaseKeyAnswerForTest() {
  std::shared_ptr<pp::amp::ChannelSession> channel;
  int version = 0;
  {
    std::lock_guard lock(impl_->mu);
    if (impl_->held_key_answers.empty()) {
      return false;
    }
    std::tie(channel, version) = impl_->held_key_answers.front();
    impl_->held_key_answers.pop_front();
  }
  if (channel) { // sent on the io lane, as every reply
    impl_->PostIo([channel, version] { Impl::SendAck(*channel, "key", version); });
  }
  return true;
}

void MediaRelayServer::SetPeersPerKeyForTest(const size_t peers) {
  std::lock_guard lock(impl_->mu);
  impl_->peers_per_key = peers;
}

void MediaRelayServer::SetPublishersSyncSpacingForTest(const std::chrono::milliseconds spacing) {
  std::lock_guard lock(impl_->mu);
  impl_->publishers_sync_spacing = spacing;
}

void MediaRelayServer::SetSeatsPerNameForTest(const size_t seats) {
  std::lock_guard lock(impl_->mu);
  impl_->seats_per_name = seats;
}

void MediaRelayServer::DetachLocal() {
  std::lock_guard lock(impl_->mu);
  impl_->DetachLocalLocked();
}

bool MediaRelayServer::IsLocalAttached() const {
  std::lock_guard lock(impl_->mu);
  return impl_->local_part_ != nullptr;
}

bool MediaRelayServer::SubscribeLocal(const uint32_t stream_id, const uint16_t channel_id) {
  std::lock_guard lock(impl_->mu);
  if (!impl_->local_part_) {
    return false;
  }
  impl_->local_part_->subscriptions.insert(MediaRelaySubKey(stream_id, channel_id));
  return true;
}

bool MediaRelayServer::UnsubscribeLocal(const uint32_t stream_id, const uint16_t channel_id) {
  std::lock_guard lock(impl_->mu);
  if (!impl_->local_part_) {
    return false;
  }
  impl_->local_part_->subscriptions.erase(MediaRelaySubKey(stream_id, channel_id));
  return true;
}

bool MediaRelayServer::SendLocal(const MediaDataFrame& frame) {
  std::shared_ptr<Impl::HostSession> session;
  std::shared_ptr<Impl::HostParticipant> part;
  {
    std::lock_guard lock(impl_->mu);
    if (!impl_->local_part_) {
      return false;
    }
    session = impl_->local_session_;
    part = impl_->local_part_;
    if (session) {
      impl_->NotePublishedLocked(*session, *part, frame.stream_id);
    }
  }
  // The local participant's sender is the capture thread: the fan-out onto the other participants' channels runs on the
  // io lane (io-affine sessions), posted, never waiting for the lane's turn and only while the server lasts. Io lane →
  // `mu` (Fanout locks it) is the io tick's order. A frame past the poster's cap is dropped, as a lossy media frame is.
  auto body = std::make_shared<const std::vector<uint8_t>>(EncodeMediaDataFrame(frame));
  impl_->metrics.frames_received.Inc();
  impl_->metrics.bytes_received.Inc(body->size());
  if (IsDataChannel(frame.channel_id)) {
    impl_->KeepDataFrame(*part, frame, body);
  }
  auto fanout = impl_->lifetime.Bind([impl = impl_.get(), session, part, frame, body] {
    impl->Fanout(session, part, /*from_remote=*/false, frame, *body);
  });
  (void)impl_->frame_poster.Post(
      runtime_, MediaLaneQueueOf(frame.channel_id, frame.channel_type == MediaChannelType::Forward), [fanout] {
        fanout();
        return true;
      });
  return true;
}

void MediaRelayServer::SetDataPolicy(MediaRelayDataPolicy policy) {
  std::lock_guard lock(impl_->mu);
  impl_->data_policy = policy;
}

void MediaRelayServer::SetLocalRepairHandler(std::function<void(uint16_t, std::vector<uint32_t>)> on_repair) {
  std::lock_guard lock(impl_->mu);
  if (impl_->local_part_) {
    impl_->local_part_->local_on_repair = std::move(on_repair);
  }
}

void MediaRelayServer::SetLocalPublishersHandler(std::function<void(const MediaRelayPublishers&)> on_publishers) {
  std::lock_guard lock(impl_->mu);
  if (!impl_->local_part_ || !impl_->local_session_) {
    return;
  }
  impl_->local_part_->publishers = static_cast<bool>(on_publishers);
  impl_->local_part_->local_on_publishers = std::move(on_publishers);
  impl_->AnnounceAllToLocked(*impl_->local_session_, *impl_->local_part_);
}

bool MediaRelayServer::RepairLocal(const uint32_t stream_id, const uint16_t channel_id, std::vector<uint32_t> seqs) {
  Impl::RepairPlan plan;
  {
    std::lock_guard lock(impl_->mu);
    if (!impl_->local_part_ || !impl_->local_session_) {
      return false;
    }
    if (seqs.size() > kMediaRelayMaxRepairSeqs) {
      seqs.resize(kMediaRelayMaxRepairSeqs);
    }
    plan = impl_->PlanRepairLocked(*impl_->local_session_, *impl_->local_part_, stream_id, channel_id, seqs);
  }
  // Its sends are the io lane's (io-affine sessions); the asker's thread posts them, never waiting for the lane.
  auto run = std::make_shared<Impl::RepairPlan>(std::move(plan));
  impl_->lifetime.Post([rt = &runtime_](std::function<void()> task) { rt->PostToIo(std::move(task)); },
                       [run, stream_id, channel_id] { Impl::RunRepair(std::move(*run), stream_id, channel_id); });
  return true;
}

} // namespace pp::mesh
