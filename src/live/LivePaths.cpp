// The mesh's live paths: a call's path mechanics, ported from the call layer's coordinator (the call itself stays
// there).
#include "mesh/live/LivePaths.h"
#include "mesh/shared/ChannelEnds.h"

#include "amp/L3/ChannelSession.h"
#include "common/Logger.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/MeshHost.h"
#include "mesh/l4/shared/ChannelSessionSlot.h"
#include "mesh/l4/shared/MediaFrame.h"
#include "mesh/live/LivePathMessages.h"
#include "mesh/shared/PendingDones.h"
#include "common/LogText.h"
#include "mesh/shared/LogKey.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>

namespace pp::mesh {

namespace {

/** A time on the paths' timer clock (ms); unset = never. */
using PathTime = std::optional<int64_t>;

bool Reached(const PathTime& at, const int64_t now) {
  return at && now >= *at;
}

/** Since `then` (0 when unset). */
int64_t MsSince(const int64_t now, const PathTime& then) {
  return then ? now - *then : 0;
}

logging::Logger& Log() {
  static logging::Logger log = logging::getLogger("LivePaths");
  return log;
}

std::vector<uint8_t> Bytes(const std::string& text) {
  return std::vector<uint8_t>(text.begin(), text.end());
}

bool IsDirect(const PeerLinkKind kind) {
  return kind == PeerLinkKind::Direct || kind == PeerLinkKind::Punched;
}

LivePathFailure Fail(const LivePathErr err, std::string why) {
  return LivePathFailure::Of(err, std::move(why));
}

/** A call's `done` the service answers because it stopped first. */
void RefuseStopped(LivePathDone& done) {
  done(Fail(LivePathErr::NotStarted, "live paths: stopped"));
}

LivePathErr ErrOf(const pp::amp::PortOpenErr err) {
  using P = pp::amp::PortOpenErr;
  switch (err) {
    case P::Ok:
      return LivePathErr::Ok;
    case P::NoAddress:
      return LivePathErr::NoAddress;
    case P::Busy:
      return LivePathErr::Busy;
    case P::Unreachable:
      return LivePathErr::Unreachable;
    case P::HandshakeFailed:
      return LivePathErr::HandshakeFailed;
    case P::VersionMismatch:
      return LivePathErr::VersionMismatch;
    case P::Refused:
      return LivePathErr::Refused;
    case P::RefusedNoHandler:
      return LivePathErr::RefusedNoHandler;
    case P::LinkGone:
      return LivePathErr::LinkGone;
    case P::Timeout:
      return LivePathErr::Timeout;
  }
  return LivePathErr::Unreachable;
}

LivePathFailure FromPort(const pp::amp::PortOpenFailure& failure, const char* what) {
  return Fail(ErrOf(failure.GetCode()), std::string("live paths: ") + what + ": " + failure.message);
}

} // namespace

const char* LivePathErrName(const LivePathErr err) {
  switch (err) {
    case LivePathErr::Ok:
      return "Ok";
    case LivePathErr::NotStarted:
      return "NotStarted";
    case LivePathErr::BadRequest:
      return "BadRequest";
    case LivePathErr::NoAddress:
      return "NoAddress";
    case LivePathErr::Busy:
      return "Busy";
    case LivePathErr::Unreachable:
      return "Unreachable";
    case LivePathErr::HandshakeFailed:
      return "HandshakeFailed";
    case LivePathErr::VersionMismatch:
      return "VersionMismatch";
    case LivePathErr::Refused:
      return "Refused";
    case LivePathErr::RefusedNoHandler:
      return "RefusedNoHandler";
    case LivePathErr::LinkGone:
      return "LinkGone";
    case LivePathErr::Timeout:
      return "Timeout";
    case LivePathErr::AlreadyOnLink:
      return "AlreadyOnLink";
    case LivePathErr::InProgress:
      return "InProgress";
    case LivePathErr::NotReady:
      return "NotReady";
    case LivePathErr::StandbyPresent:
      return "StandbyPresent";
    case LivePathErr::PeerRefused:
      return "PeerRefused";
    case LivePathErr::RelayOnly:
      return "RelayOnly";
    case LivePathErr::Closed:
      return "Closed";
  }
  return "?";
}

const char* LivePathsGoneName(const LivePathsGone why) {
  switch (why) {
    case LivePathsGone::Timeout:
      return "Timeout";
    case LivePathsGone::LinkLost:
      return "LinkLost";
    case LivePathsGone::ClosedByPeer:
      return "ClosedByPeer";
    case LivePathsGone::Closed:
      return "Closed";
    case LivePathsGone::ReconnectWindow:
      return "ReconnectWindow";
  }
  return "?";
}

struct LivePathsImpl : std::enable_shared_from_this<LivePathsImpl> {
  /** One channel of a path: the token its handlers carry, the session once bound, who opened it. */
  struct Channel {
    uint64_t token = 0;
    std::shared_ptr<pp::amp::ChannelSession> session;
    bool outbound = false;
    explicit operator bool() const { return session != nullptr; }
  };

  /** One path of a set: a link, the call's channels on it, its kind and generation, liveness stamps. */
  struct Path {
    pp::amp::LinkHandle link{};
    PeerLinkKind kind = PeerLinkKind::Unknown;
    /** Within the set (0 = the path it started on). */
    uint32_t gen = 0;
    Channel control;
    Channel media;
    /** Last heartbeat / control / media received on it, and our last heartbeat on it. */
    PathTime last_rx;
    PathTime last_hb_tx;
  };

  using Phase = LivePathState::Phase;

  /** One call's paths (less the session: hello, keys and callbacks are the caller's). */
  struct Set {
    uint64_t id = 0;
    std::string peer_id;
    bool inbound = false;
    bool accepted = false;
    Phase phase = Phase::Opening;
    LivePathSetOptions options;
    LivePathEvents events;
    /** Inbound, before Accept: the caller's control messages, delivered at Accept. */
    std::vector<std::vector<uint8_t>> held_control;
    /** Not ready by then: gone (Timeout). */
    PathTime ready_deadline;
    LivePathDone open_done;
    LivePathDone media_done;
    bool media_opening = false;

    Path active;
    std::optional<Path> candidate;
    std::optional<Path> retiring;
    std::optional<Path> standby;
    bool peer_heartbeats = false;
    PathTime failed_over_at;
    /** Set while the set has no path (lost the last one); a migration clears it. */
    PathTime reconnect_deadline;
    bool Reconnecting() const { return reconnect_deadline.has_value(); }
    /** Held `on_path_lost` while a quiet rebind runs: raised then unless a migration brings the set back first. */
    PathTime path_lost_notify_at;
    /** The peer closed the active media channel while its control is up: its word is awaited until then. */
    PathTime bye_await_deadline;

    struct Migration {
      /** This side drives it (opens the channels, sends migrate / path_release). */
      bool initiator = false;
      int64_t deadline = 0;
      LivePathDone done;
      /** `path_add`: the new path becomes the standby; TX stays. */
      bool standby_only = false;
    };
    std::optional<Migration> migration;
    /** A MigrateTo / AddStandby by spec is reaching the peer (no candidate yet). */
    bool reaching = false;
    bool drove_switch = false;
    PathTime switched_at;
    bool rx_since_switch = false;
    bool release_sent = false;
    /** The direct link this set left for the relay; never auto-upgraded back onto. */
    pp::amp::LinkHandle left_direct{};
    bool auto_upgrade = false;
    int64_t auto_upgrade_backoff_ms = kLivePathAutoUpgradeBackoffMs;
    PathTime next_auto_upgrade;
    /** Receive-side seq de-dupe per media channel: overlapping paths can deliver a frame twice. */
    std::unordered_map<uint8_t, LiveSeqWindow> rx_seq;
  };

  /** An inbound control channel before its first message (a pending set). */
  struct Placeholder {
    std::shared_ptr<pp::amp::ChannelSession> session;
    pp::amp::LinkHandle link{};
    std::string peer_id;
    PeerLinkKind kind = PeerLinkKind::Unknown;
    int64_t deadline = 0;
  };

  enum class Role : uint8_t { Control, Media };

  /** The set, path and role a channel token belongs to (nulls: none). */
  struct Owner {
    Set* set = nullptr;
    Path* path = nullptr;
    Role role = Role::Control;
  };

  LivePathsImpl(const pp::amp::AmpGuest& g, std::shared_ptr<LivePathPort> p, LivePaths::Options o,
                const MeshLimits& base)
      : guest(g),
        port(std::move(p)),
        options(o),
        limits(EffectiveLimits(base, o.limits)),
        frame_poster(o.send_queue_cap) {
    dones.Open();
  }

  /** A limit's value in ms (EffectiveLimits sets every field). */
  static int64_t Ms(const std::optional<std::chrono::milliseconds>& limit) { return limit ? limit->count() : 0; }

  /** Hold `done` until answered (null: none to hold); the done to hand on answers it. Null when stopped (answered). */
  std::optional<LivePathDone> HoldDone(LivePathDone done) {
    if (!done) {
      return LivePathDone{};
    }
    auto pending = dones.Hold(std::move(done), RefuseStopped);
    if (!pending) {
      return std::nullopt;
    }
    return LivePathDone([pending](LivePathRoe result) { (void)pending->Answer(std::move(result)); });
  }

  pp::amp::AmpGuest guest; // the host's guest view of Amp: its runtime outlives this
  std::shared_ptr<LivePathPort> port;
  const LivePaths::Options options;
  /** The timers (v12): the host's limits, or a Desktop's preset, with Options::limits' overrides. */
  const MeshLimits limits;
  /** Send's frames onto their session: posted to the lane, never waiting for its turn; audio apart (TC014). */
  mutable MediaLanePosters frame_poster;

  mutable std::mutex mu;
  /** Events and dones collected under `mu`, run once it is released. */
  std::vector<std::function<void()>> deferred;

  /** Holds `mu`; on release runs what was deferred under it. */
  class Locked {
  public:
    explicit Locked(LivePathsImpl& impl) : impl_(impl), lock_(impl.mu) {}
    ~Locked() { Release(); }
    Locked(const Locked&) = delete;
    Locked& operator=(const Locked&) = delete;
    void Release() {
      if (!lock_.owns_lock()) {
        return;
      }
      std::vector<std::function<void()>> run;
      run.swap(impl_.deferred);
      lock_.unlock();
      for (auto& fn : run) {
        fn();
      }
    }

  private:
    LivePathsImpl& impl_;
    std::unique_lock<std::mutex> lock_;
  };

  std::atomic<bool> stopped{false};
  /**
   * The callers' dones not answered yet (v11.4.1): StopAll answers those still pending NotStarted — a call queued on
   * the lane when the runtime stops draining it is answered, never dropped. Open until StopAll.
   */
  PendingDones<LivePathDone> dones;
  std::atomic<bool> ignore_path_requests_for_test{false};
  std::atomic<PeerLinkKind> silenced_kind_for_test{PeerLinkKind::Unknown};
  std::atomic<uint64_t> next_id{1};
  pp::amp::AmpGuest::IoTickId tick_id = 0;
  pp::amp::LinkEventListenerId link_listener{};
  LivePaths::InboundHandler on_inbound; // mu

  std::map<uint64_t, std::unique_ptr<Set>> sets;          // mu
  std::unordered_map<uint64_t, Placeholder> placeholders; // mu: by token

  // ---- basics ------------------------------------------------------------------------------------------------------

  int64_t NowMs() const { return options.timer_clock ? options.timer_clock->NowMs() : guest.NowMs(); }

  uint64_t NextId() { return next_id.fetch_add(1, std::memory_order_relaxed); }

  void Defer(std::function<void()> fn) { deferred.push_back(std::move(fn)); }

  void Post(std::function<void()> task) {
    if (stopped.load(std::memory_order_acquire)) {
      return;
    }
    guest.PostToIo([weak = weak_from_this(), task = std::move(task)]() {
      if (auto self = weak.lock(); self && !self->stopped.load(std::memory_order_acquire)) {
        task();
      }
    });
  }

  std::shared_ptr<LivePathSet> Handle(const uint64_t id) {
    return std::shared_ptr<LivePathSet>(new LivePathSet(weak_from_this(), id));
  }

  Set* FindSet(const uint64_t id) {
    const auto it = sets.find(id);
    return it == sets.end() ? nullptr : it->second.get();
  }
  const Set* FindSet(const uint64_t id) const {
    const auto it = sets.find(id);
    return it == sets.end() ? nullptr : it->second.get();
  }

  static bool PathHolds(const Path& path, const uint64_t token, Role& role) {
    if (path.control.token == token) {
      role = Role::Control;
      return true;
    }
    if (path.media.token == token) {
      role = Role::Media;
      return true;
    }
    return false;
  }

  Owner FindOwner(const uint64_t token) {
    for (auto& [_, set] : sets) {
      Role role = Role::Control;
      if (PathHolds(set->active, token, role)) {
        return {set.get(), &set->active, role};
      }
      for (auto* slot : {&set->candidate, &set->retiring, &set->standby}) {
        if (*slot && PathHolds(**slot, token, role)) {
          return {set.get(), &**slot, role};
        }
      }
    }
    return {};
  }

  static LivePathSlot SlotOf(const Set& set, const Path* path) {
    if (set.candidate && path == &*set.candidate) {
      return LivePathSlot::Candidate;
    }
    if (set.retiring && path == &*set.retiring) {
      return LivePathSlot::Retiring;
    }
    if (set.standby && path == &*set.standby) {
      return LivePathSlot::Standby;
    }
    return LivePathSlot::Active;
  }

  /** On the lane: the path's link is not up any more (or it never had one: a lost set's empty active path). */
  bool PathLinkMissing(const Set& set, const Path& path) const {
    if (!path.link.valid()) {
      return true;
    }
    for (const auto& snap : guest.LinksOfPeer(set.peer_id)) {
      if (snap.handle == path.link) {
        return false;
      }
    }
    return true;
  }

  /** The migration glare winner for `set`: offerer, then PeerId order. */
  bool LocalWins(const Set& set) const {
    return LocalWinsLivePathGlare(set.options.offerer, set.options.remote_offerer.value_or(!set.options.offerer),
                                  guest.LocalPeerId(), set.peer_id);
  }

  static void DropChannel(Channel& channel) {
    CloseQuietSlot(channel.session);
    channel = Channel{};
  }

  static void DropPath(Path& path) {
    DropChannel(path.control);
    DropChannel(path.media);
  }

  /** Send `text` on `channel` (its session's, on the lane). False when it is gone or the write failed. */
  static bool SendOn(const Channel& channel, const std::string& text) {
    return channel.session && channel.session->Send(Bytes(text));
  }

  // ---- handlers (every channel's carry a token, never the session: no cycle through the session) -------------------

  pp::amp::PortHandlers Handlers(const uint64_t token, const Role role) {
    pp::amp::PortHandlers handlers;
    std::weak_ptr<LivePathsImpl> weak = weak_from_this();
    if (role == Role::Control) {
      handlers.on_frame = [weak, token](Roe<std::vector<uint8_t>> body) {
        if (auto self = weak.lock(); self && body) {
          self->OnControlFrame(token, *body);
        }
        return true;
      };
    } else {
      handlers.on_frame = [weak, token](Roe<std::vector<uint8_t>> body) {
        if (auto self = weak.lock(); self && body) {
          self->OnMediaFrame(token, *body);
        }
        return true;
      };
    }
    handlers.on_closed = [weak, token](const auto& reason) {
      if (auto self = weak.lock()) {
        self->PostClosed(token, AsChannelEnd(reason));
      }
    };
    return handlers;
  }

  void Bind(const std::shared_ptr<pp::amp::ChannelSession>& session, const uint64_t token, const Role role) {
    auto handlers = Handlers(token, role);
    session->SetFrameHandler(std::move(handlers.on_frame));
    session->SetClosedCallback(std::move(handlers.on_closed));
  }

  /**
   * A channel's close runs on the lane in a task of its own: a failed write closes a session inside
   * whatever sent on it, under this service's lock.
   */
  void PostClosed(const uint64_t token, const pp::amp::ChannelEnd end) {
    Post([weak = weak_from_this(), token, end]() {
      if (auto self = weak.lock()) {
        self->OnChannelClosed(token, end);
      }
    });
  }

  // ---- inbound -----------------------------------------------------------------------------------------------------

  void OnInbound(pp::amp::PortChannel channel) {
    if (stopped.load(std::memory_order_acquire) || !channel.session) {
      if (channel.session) {
        channel.session->Reset();
      }
      return;
    }
    const uint64_t token = NextId();
    if (channel.cls == pp::amp::ChannelClass::RealtimeControl) {
      Bind(channel.session, token, Role::Control);
      Locked lock(*this);
      Placeholder held;
      held.session = channel.session;
      held.link = channel.link;
      held.peer_id = channel.peer_id;
      held.kind = LivePathLinkKind(guest, channel.peer_id, channel.link);
      held.deadline = NowMs() + kLivePathPlaceholderTimeoutMs;
      placeholders.emplace(token, std::move(held));
      return;
    }
    if (channel.cls != pp::amp::ChannelClass::Realtime) {
      channel.session->Reset();
      return;
    }
    Locked lock(*this);
    // The driver's media channel on an accepted candidate path completes the switch.
    for (auto& [_, set] : sets) {
      if (set->candidate && set->migration && !set->migration->initiator && !set->candidate->media &&
          set->candidate->link == channel.link) {
        Bind(channel.session, token, Role::Media);
        set->candidate->media = Channel{token, channel.session, false};
        CompleteCandidate(*set);
        return;
      }
    }
    // The media of an inbound set on that link (an accepted one first): the peer opens it after its session's answer.
    Set* target = nullptr;
    for (const bool accepted : {true, false}) {
      for (auto& [_, set] : sets) {
        if (set->inbound && set->accepted == accepted && set->phase == Phase::Control && set->active.control &&
            !set->active.media && set->active.link == channel.link) {
          target = set.get();
          break;
        }
      }
      if (target) {
        break;
      }
    }
    if (!target) {
      Defer([session = channel.session]() { session->Reset(); });
      return;
    }
    Bind(channel.session, token, Role::Media);
    target->active.media = Channel{token, channel.session, false};
    MaybeReady(*target);
  }

  /** The set's active path has control and media (inbound: accepted): it is ready. */
  void MaybeReady(Set& set) {
    if (set.phase != Phase::Control || !set.active.control || !set.active.media || (set.inbound && !set.accepted)) {
      return;
    }
    set.phase = Phase::Ready;
    set.active.last_rx = NowMs();
    set.ready_deadline = {};
    Log().info << "live paths: ready set=" << set.id << " tag=" << set.options.tag
               << " path=" << PeerLinkKindName(set.active.kind);
    if (set.events.on_ready) {
      Defer(set.events.on_ready);
    }
  }

  /** A placeholder's first message is no path message: an inbound set, handed to the caller. */
  void StartInboundSet(const uint64_t token, Placeholder held, const std::vector<uint8_t>& first) {
    auto set = std::make_unique<Set>();
    set->id = NextId();
    set->inbound = true;
    set->phase = Phase::Control;
    set->peer_id = held.peer_id;
    set->active.link = held.link;
    set->active.kind = held.kind;
    set->active.control = Channel{token, std::move(held.session), false};
    set->active.last_rx = NowMs();
    set->ready_deadline = NowMs() + kLivePathConnectTimeoutMs;
    const uint64_t id = set->id;
    const std::string peer_id = set->peer_id;
    sets.emplace(id, std::move(set));
    if (!on_inbound) {
      Erase(id, Fail(LivePathErr::Closed, "live paths: not serving"));
      return;
    }
    Defer([handler = on_inbound, handle = Handle(id), peer_id, first]() { handler(handle, peer_id, first); });
  }

  void Accept(const uint64_t id, LivePathSetOptions accepted, LivePathEvents events) {
    Locked lock(*this);
    Set* set = FindSet(id);
    if (!set || !set->inbound || set->accepted || set->phase == Phase::Closed) {
      return;
    }
    set->accepted = true;
    set->options = std::move(accepted);
    set->events = std::move(events);
    if (set->events.on_control) {
      for (auto& message : set->held_control) {
        Defer([cb = set->events.on_control, message = std::move(message)]() { cb(message); });
      }
    }
    set->held_control.clear();
    MaybeReady(*set);
  }

  // ---- control and media frames ------------------------------------------------------------------------------------

  void OnControlFrame(const uint64_t token, const std::vector<uint8_t>& body) {
    const std::string json(body.begin(), body.end());
    const auto message = DecodeLivePathMessage(json);
    if (!message) {
      return; // not a JSON object: nobody's message
    }
    Locked lock(*this);
    if (auto held = placeholders.find(token); held != placeholders.end()) {
      switch (message->type) {
        case LivePathMessageType::Migrate:
        case LivePathMessageType::PathAdd:
          if (!ignore_path_requests_for_test.load(std::memory_order_relaxed)) {
            HandleMigrate(token, *message, message->type == LivePathMessageType::PathAdd);
          }
          return;
        case LivePathMessageType::Other: {
          Placeholder taken = std::move(held->second);
          placeholders.erase(held);
          StartInboundSet(token, std::move(taken), body);
          return;
        }
        default:
          return; // a path message that opens nothing
      }
    }
    Owner owner = FindOwner(token);
    if (!owner.set || owner.role != Role::Control) {
      return;
    }
    Set& set = *owner.set;
    // Anything on a path's control channel proves the path alive.
    owner.path->last_rx = NowMs();
    switch (message->type) {
      case LivePathMessageType::Heartbeat:
        set.peer_heartbeats = true;
        // The peer's active-path heartbeat on our standby: it moved there — follow.
        if (message->active && set.standby && owner.path == &*set.standby && set.phase == Phase::Ready &&
            !set.candidate && !set.retiring) {
          FailOverToStandby(set, "peer moved to this path");
        }
        return;
      case LivePathMessageType::MigrateAck:
        HandleMigrateAck(set, owner.path, *message);
        return;
      case LivePathMessageType::PathRelease:
        HandlePathRelease(set, owner.path, *message);
        return;
      case LivePathMessageType::PathReleaseAck:
        HandlePathReleaseAck(set, owner.path, *message);
        return;
      case LivePathMessageType::Migrate:
      case LivePathMessageType::PathAdd:
        return; // only the first message of a new control channel opens a path
      case LivePathMessageType::Other:
        break;
    }
    if (set.inbound && !set.accepted) {
      set.held_control.push_back(body);
      return;
    }
    if (set.events.on_control) {
      Defer([cb = set.events.on_control, body]() { cb(body); });
    }
  }

  void OnMediaFrame(const uint64_t token, const std::vector<uint8_t>& body) {
    std::function<void(const LiveMediaFrame&)> on_media;
    LiveMediaFrame frame;
    {
      Locked lock(*this);
      Owner owner = FindOwner(token);
      if (!owner.set || owner.role != Role::Media || owner.set->phase != Phase::Ready) {
        return;
      }
      Set& set = *owner.set;
      owner.path->last_rx = NowMs();
      if (owner.path == &set.active) {
        set.rx_since_switch = true;
      }
      // The clear header only (the caller opens the seal): the channel is the peer's, authenticated by its link.
      auto header = DecodeMediaDataFrameHeader(std::span<const uint8_t>(body.data(), body.size()));
      if (!header) {
        return;
      }
      const auto channel = static_cast<uint8_t>(header->channel_id);
      if (!set.rx_seq[channel].Accept(header->seq)) {
        return; // the same frame over the other path
      }
      on_media = set.events.on_media;
      frame.channel = channel;
      frame.seq = header->seq;
      frame.path_gen = owner.path->gen;
      frame.kind = owner.path->kind;
    }
    if (on_media) {
      frame.frame = body;
      on_media(frame);
    }
  }

  // ---- closes ------------------------------------------------------------------------------------------------------

  void OnChannelClosed(const uint64_t token, const pp::amp::ChannelEnd& end) {
    const std::string why = ChannelEndName(end);
    Locked lock(*this);
    if (auto held = placeholders.find(token); held != placeholders.end()) {
      CloseQuietSlot(held->second.session);
      placeholders.erase(held);
      return;
    }
    Owner owner = FindOwner(token);
    if (!owner.set) {
      return;
    }
    Set& set = *owner.set;
    LiveChannelCloseInput in;
    in.slot = SlotOf(set, owner.path);
    in.ready = set.phase == Phase::Ready;
    in.remote_terminal = EndedByPeer(end);
    switch (RouteLiveChannelClose(in)) {
      case LiveChannelCloseAction::DropPlaceholder:
        return;
      case LiveChannelCloseAction::AbandonCandidate:
        AbandonMigrationLinkLost(set, "candidate path channel closed (" + why + ")");
        return;
      case LiveChannelCloseAction::DropRetiring:
        DropPath(*set.retiring);
        set.retiring.reset();
        return;
      case LiveChannelCloseAction::DropStandby:
        Log().info << "live paths: standby closed set=" << set.id << " reason=" << why;
        DropPath(*set.standby);
        set.standby.reset();
        return;
      case LiveChannelCloseAction::ActivePathClosed:
        OnActivePathClosed(set, owner.role, end);
        return;
      case LiveChannelCloseAction::TearDown:
      case LiveChannelCloseAction::TearDownByPeer: {
        const bool by_peer = in.remote_terminal;
        GoneLocked(set.id, by_peer ? LivePathsGone::ClosedByPeer : LivePathsGone::Closed,
                   "channel closed before ready (" + why + ")");
        return;
      }
    }
  }

  LiveActiveCloseInput ActiveCloseInput(const Set& set, const Role role, const bool remote_close) const {
    LiveActiveCloseInput in;
    in.media = role == Role::Media;
    in.remote_close = remote_close;
    in.control_open = static_cast<bool>(set.active.control);
    in.retiring_alive = set.retiring && !PathLinkMissing(set, *set.retiring);
    in.standby_alive = set.standby && !PathLinkMissing(set, *set.standby);
    return in;
  }

  /** A channel of a ready set's active path closed, not by this end. */
  void OnActivePathClosed(Set& set, const Role role, const pp::amp::ChannelEnd& end) {
    const LiveActiveCloseAction action = DecideLiveActiveClose(ActiveCloseInput(set, role, EndedByPeer(end)));
    if (action == LiveActiveCloseAction::AwaitControl) {
      DropChannel(set.active.media);
      set.bye_await_deadline = NowMs() + kLivePathByeAwaitMs;
      Log().info << "live paths: media closed by the peer set=" << set.id << " — waiting " << kLivePathByeAwaitMs
                 << "ms for its control channel";
      return;
    }
    LoseActivePath(set, action, std::string("active path closed (") + ChannelEndName(end) + ")");
  }

  /** The active path is gone: fall back, fail over, or wait for a new path (never the call's end). */
  void LoseActivePath(Set& set, const LiveActiveCloseAction action, const std::string& why) {
    set.bye_await_deadline = {};
    switch (action) {
      case LiveActiveCloseAction::FallBackToRetiring:
        FallBackToRetiring(set, why);
        return;
      case LiveActiveCloseAction::FailOverToStandby:
        FailOverToStandby(set, why);
        // A path whose channel closed is no standby (FailOverToStandby keeps a merely silent one).
        if (set.standby) {
          DropPath(*set.standby);
          set.standby.reset();
        }
        return;
      case LiveActiveCloseAction::AwaitControl:
      case LiveActiveCloseAction::PathLost:
        EnterPathLost(set, why);
        return;
    }
  }

  /** IO tick: the peer closed the active media channel and its control channel said nothing since. */
  void MaybeEndByeAwait(Set& set, const int64_t now) {
    if (!Reached(set.bye_await_deadline, now)) {
      return;
    }
    set.bye_await_deadline = {};
    if (set.active.media || set.Reconnecting()) {
      return; // a migration replaced the path meanwhile
    }
    LoseActivePath(set, DecideLiveActiveClose(ActiveCloseInput(set, Role::Media, /*remote_close=*/false)),
                   "active media channel closed, no word");
  }

  // ---- ends --------------------------------------------------------------------------------------------------------

  /** Erase the set: its channels quietly; its pending dones answer `failure`. No event. */
  void Erase(const uint64_t id, const LivePathFailure& failure) {
    auto it = sets.find(id);
    if (it == sets.end()) {
      return;
    }
    Set& set = *it->second;
    set.phase = Phase::Closed;
    DropPath(set.active);
    for (auto* slot : {&set.candidate, &set.retiring, &set.standby}) {
      if (*slot) {
        DropPath(**slot);
      }
    }
    for (LivePathDone* done : {&set.open_done, &set.media_done}) {
      if (*done) {
        Defer([done = std::move(*done), failure]() { done(failure); });
      }
    }
    if (set.migration && set.migration->done) {
      Defer([done = std::move(set.migration->done), failure]() { done(failure); });
    }
    sets.erase(it);
  }

  /** The set is gone by itself: `on_paths_gone(why)`, then erased. */
  void GoneLocked(const uint64_t id, const LivePathsGone why, const std::string& detail) {
    Set* set = FindSet(id);
    if (!set) {
      return;
    }
    Log().info << "live paths: gone set=" << id << " tag=" << set->options.tag << " why=" << LivePathsGoneName(why)
               << " (" << detail << ")";
    if (set->events.on_paths_gone) {
      Defer([cb = set->events.on_paths_gone, why]() { cb(why); });
    }
    Erase(id, Fail(LivePathErr::Closed, "live paths: " + detail));
  }

  /** `bye` on the active path's control channel, ahead of its close. */
  void SayBye(Set& set) {
    if (set.phase != Phase::Ready || set.Reconnecting() || PathLinkMissing(set, set.active)) {
      return; // nothing live to say it on: the peer hears it from the call's own lane
    }
    const bool sent = SendOn(set.active.control, EncodeLivePathBye());
    Log().info << "live paths: bye set=" << set.id << " sent=" << (sent ? 1 : 0);
  }

  void Close(const uint64_t id, const bool say_bye) {
    Locked lock(*this);
    Set* set = FindSet(id);
    if (!set) {
      return;
    }
    if (say_bye) {
      SayBye(*set);
    }
    Erase(id, Fail(LivePathErr::Closed, "live paths: closed"));
  }

  // ---- outbound open -----------------------------------------------------------------------------------------------

  std::shared_ptr<LivePathSet> Open(const std::string& peer_id, const LivePathSpec& spec,
                                    LivePathSetOptions set_options, const std::chrono::milliseconds within,
                                    LivePathEvents events, LivePathDone done) {
    const uint64_t id = NextId();
    auto handle = Handle(id);
    std::optional<LivePathDone> held = HoldDone(std::move(done));
    if (!held) {
      return handle; // stopped: answered NotStarted at once
    }
    done = std::move(*held);
    if (peer_id.empty() || set_options.tag.empty()) {
      if (done) {
        guest.PostToIo([done = std::move(done)]() {
          done(Fail(LivePathErr::BadRequest, "live paths: a set needs a peer and a tag"));
        });
      }
      return handle;
    }
    auto set = std::make_unique<Set>();
    set->id = id;
    set->peer_id = peer_id;
    set->options = std::move(set_options);
    set->options.relay_only = set->options.relay_only || spec.relay_only;
    set->events = std::move(events);
    set->open_done = std::move(done);
    {
      Locked lock(*this);
      if (stopped.load(std::memory_order_acquire)) {
        return handle; // StopAll ran meanwhile: it answered the held done
      }
      set->ready_deadline = NowMs() + std::max<int64_t>(within.count(), 0);
      sets.emplace(id, std::move(set));
    }
    PeerReachRequest request = spec.reach;
    Post([weak = weak_from_this(), id, peer_id, request, within]() mutable {
      if (auto self = weak.lock()) {
        self->BeginOpen(id, peer_id, std::move(request), within);
      }
    });
    return handle;
  }

  void BeginOpen(const uint64_t id, const std::string& peer_id, PeerReachRequest request,
                 const std::chrono::milliseconds within) {
    Locked lock(*this);
    Set* set = FindSet(id);
    if (!set || set->phase != Phase::Opening) {
      return;
    }
    request.exclude_direct = request.exclude_direct || set->options.relay_only;
    const uint64_t token = NextId();
    Log().info << "live paths: open set=" << id << " tag=" << set->options.tag << " peer=" << logging::LogId(peer_id)
               << " relay_only=" << (set->options.relay_only ? 1 : 0);
    Defer([self = shared_from_this(), id, token, peer_id, request, within]() {
      self->port->Open(peer_id, request, pp::amp::ChannelClass::RealtimeControl, within,
                       self->Handlers(token, Role::Control),
                       [weak = self->weak_from_this(), id, token](MeshPortOpenRoe opened) {
                         if (auto impl = weak.lock()) {
                           impl->OnControlOpened(id, token, std::move(opened));
                         }
                       });
    });
  }

  void OnControlOpened(const uint64_t id, const uint64_t token, MeshPortOpenRoe opened) {
    Locked lock(*this);
    Set* set = FindSet(id);
    if (!set || set->phase != Phase::Opening) {
      if (opened) {
        CloseQuietSlot(opened.value().channel.session);
      }
      return;
    }
    if (!opened) {
      Log().info << "live paths: open failed set=" << id << " (" << opened.error().message << ")";
      LivePathDone done = std::move(set->open_done);
      set->open_done = nullptr;
      Erase(id, FromPort(opened.error(), "control channel"));
      if (done) {
        Defer([done = std::move(done), failure = FromPort(opened.error(), "control channel")]() { done(failure); });
      }
      return;
    }
    MeshPortChannel channel = std::move(opened.value());
    if (set->options.relay_only && channel.kind != PeerLinkKind::Relayed) {
      CloseQuietSlot(channel.channel.session);
      LivePathDone done = std::move(set->open_done);
      set->open_done = nullptr;
      Erase(id, Fail(LivePathErr::RelayOnly, "live paths: a relay-only set's control opened on a link not relayed"));
      if (done) {
        Defer([done = std::move(done)]() {
          done(Fail(LivePathErr::RelayOnly, "live paths: a relay-only set's control opened on a link not relayed"));
        });
      }
      return;
    }
    set->phase = Phase::Control;
    if (!channel.channel.peer_id.empty()) {
      set->peer_id = channel.channel.peer_id; // the link's authenticated PeerId (the open may name a dial key)
    }
    set->active.link = channel.channel.link;
    set->active.kind = channel.kind;
    set->active.control = Channel{token, std::move(channel.channel.session), true};
    set->active.last_rx = NowMs();
    Log().info << "live paths: control open set=" << id << " path=" << PeerLinkKindName(set->active.kind);
    if (set->open_done) {
      Defer([done = std::move(set->open_done)]() { done(LivePathRoe()); });
      set->open_done = nullptr;
    }
  }

  void OpenMedia(const uint64_t id, LivePathDone done) {
    Locked lock(*this);
    Set* set = FindSet(id);
    const auto refuse = [&](const LivePathErr err, const char* why) {
      if (done) {
        Defer([done = std::move(done), err, why]() { done(Fail(err, why)); });
      }
    };
    if (!set) {
      return refuse(LivePathErr::Closed, "live paths: the set is gone");
    }
    if (set->inbound || set->phase != Phase::Control || !set->active.control || set->active.media) {
      return refuse(LivePathErr::BadRequest, "live paths: media opens once, on an outbound set's control path");
    }
    if (set->media_opening) {
      return refuse(LivePathErr::InProgress, "live paths: media is opening");
    }
    set->media_opening = true;
    set->media_done = std::move(done);
    const uint64_t token = NextId();
    const auto remaining =
        std::chrono::milliseconds(std::max<int64_t>(set->ready_deadline.value_or(NowMs()) - NowMs(), 0));
    const pp::amp::LinkHandle link = set->active.link;
    Defer([self = shared_from_this(), id, token, link, remaining]() {
      self->port->Open(link, pp::amp::ChannelClass::Realtime, remaining, self->Handlers(token, Role::Media),
                       [weak = self->weak_from_this(), id, token](MeshPortOpenRoe opened) {
                         if (auto impl = weak.lock()) {
                           impl->OnMediaOpened(id, token, std::move(opened));
                         }
                       });
    });
  }

  void OnMediaOpened(const uint64_t id, const uint64_t token, MeshPortOpenRoe opened) {
    Locked lock(*this);
    Set* set = FindSet(id);
    if (!set || !set->media_opening) {
      if (opened) {
        CloseQuietSlot(opened.value().channel.session);
      }
      return;
    }
    set->media_opening = false;
    LivePathDone done = std::move(set->media_done);
    set->media_done = nullptr;
    if (!opened) {
      const auto failure = FromPort(opened.error(), "media channel");
      Erase(id, failure);
      if (done) {
        Defer([done = std::move(done), failure]() { done(failure); });
      }
      return;
    }
    set->active.media = Channel{token, std::move(opened.value().channel.session), true};
    if (done) {
      Defer([done = std::move(done)]() { done(LivePathRoe()); });
    }
    MaybeReady(*set);
  }

  // ---- make-before-break migration ---------------------------------------------------------------------------------

  /** Why a set cannot start a migration or standby add now (nullopt: it can). */
  std::optional<LivePathFailure> CannotMigrate(const Set& set, const bool standby_only) const {
    if (set.phase != Phase::Ready) {
      return Fail(LivePathErr::NotReady, "live paths: no live set");
    }
    if (set.candidate || set.retiring || set.migration || set.reaching) {
      return Fail(LivePathErr::InProgress, "live paths: a migration is in progress");
    }
    if (standby_only && set.standby) {
      return Fail(LivePathErr::StandbyPresent, "live paths: the set already has a standby");
    }
    return std::nullopt;
  }

  /** Why `link` (of `kind`) cannot be the set's candidate (nullopt: it can). */
  std::optional<LivePathFailure> CannotTake(const Set& set, const pp::amp::LinkHandle link,
                                            const PeerLinkKind kind) const {
    if (kind == PeerLinkKind::Unknown) {
      return Fail(LivePathErr::Unreachable, "live paths: candidate link not connected");
    }
    if (link == set.active.link) {
      return Fail(LivePathErr::AlreadyOnLink, "live paths: already on that link");
    }
    if (set.options.relay_only && kind != PeerLinkKind::Relayed) {
      return Fail(LivePathErr::RelayOnly, "live paths: a relay-only set takes relayed links only");
    }
    return std::nullopt;
  }

  void Answer(LivePathDone done, const LivePathFailure& failure) {
    if (done) {
      Defer([done = std::move(done), failure]() { done(failure); });
    }
  }

  /** Initiator: a candidate on `link`; its control channel opens through the port, then `migrate` / `path_add`. */
  void BeginMigrationLocked(Set& set, const pp::amp::LinkHandle link, LivePathDone done, const bool standby_only) {
    if (auto refused = CannotMigrate(set, standby_only)) {
      return Answer(std::move(done), *refused);
    }
    const PeerLinkKind kind = LivePathLinkKind(guest, set.peer_id, link);
    if (auto refused = CannotTake(set, link, kind)) {
      return Answer(std::move(done), *refused);
    }
    StartCandidate(set, link, kind, std::move(done), standby_only, /*control=*/{});
  }

  /** The candidate (gen + 1) and the migration; `control` when the reach opened it already, else opened here. */
  void StartCandidate(Set& set, const pp::amp::LinkHandle link, const PeerLinkKind kind, LivePathDone done,
                      const bool standby_only, Channel control) {
    if (set.standby && link == set.standby->link) {
      DropPath(*set.standby); // fresh channels on that link replace the warm ones
      set.standby.reset();
    }
    Path candidate;
    candidate.link = link;
    candidate.kind = kind;
    candidate.gen = set.active.gen + 1;
    const uint32_t gen = candidate.gen;
    set.candidate = std::move(candidate);
    LivePathsImpl::Set::Migration migration;
    migration.initiator = true;
    migration.deadline = NowMs() + Ms(limits.migrate_timeout);
    migration.done = std::move(done);
    migration.standby_only = standby_only;
    set.migration = std::move(migration);
    Log().info << "live paths: " << (standby_only ? "standby add" : "migrate") << " start set=" << set.id
               << " path_gen=" << gen << " to=" << PeerLinkKindName(kind);
    if (control) {
      CandidateControlOpen(set, std::move(control));
      return;
    }
    const uint64_t token = NextId();
    const uint64_t id = set.id;
    const auto within = std::chrono::milliseconds(Ms(limits.migrate_timeout));
    Defer([self = shared_from_this(), id, gen, token, link, within]() {
      self->port->Open(link, pp::amp::ChannelClass::RealtimeControl, within, self->Handlers(token, Role::Control),
                       [weak = self->weak_from_this(), id, gen, token](MeshPortOpenRoe opened) {
                         if (auto impl = weak.lock()) {
                           impl->OnCandidateControlOpened(id, gen, token, std::move(opened));
                         }
                       });
    });
  }

  /** The candidate's control channel is open: bind it and send `migrate` / `path_add`. */
  void CandidateControlOpen(Set& set, Channel control) {
    set.candidate->control = std::move(control);
    if (!SendOn(set.candidate->control, EncodeLivePathMigrate(set.options.tag, set.options.media_epoch,
                                                              set.candidate->gen, set.migration->standby_only))) {
      AbandonMigration(set, LivePathErr::Closed, "migrate send failed");
    }
  }

  /** The migration still waits for this candidate (its gen) and its channel of `role`. */
  Set* PendingCandidate(const uint64_t id, const uint32_t gen) {
    Set* set = FindSet(id);
    if (!set || !set->candidate || !set->migration || !set->migration->initiator || set->candidate->gen != gen) {
      return nullptr;
    }
    return set;
  }

  void OnCandidateControlOpened(const uint64_t id, const uint32_t gen, const uint64_t token, MeshPortOpenRoe opened) {
    Locked lock(*this);
    Set* set = PendingCandidate(id, gen);
    if (!set || set->candidate->control) {
      if (opened) {
        CloseQuietSlot(opened.value().channel.session);
      }
      return;
    }
    if (!opened) {
      AbandonCandidateOpen(*set, opened.error(), "candidate control channel refused");
      return;
    }
    CandidateControlOpen(*set, Channel{token, std::move(opened.value().channel.session), true});
  }

  /** MigrateTo / AddStandby by spec: reach the peer first, through the port (the control opens on the reached link). */
  void ReachThenMigrate(const uint64_t id, const LivePathSpec& spec, const std::chrono::milliseconds within,
                        LivePathDone done, const bool standby_only) {
    Locked lock(*this);
    Set* set = FindSet(id);
    if (!set) {
      return Answer(std::move(done), Fail(LivePathErr::Closed, "live paths: the set is gone"));
    }
    if (auto refused = CannotMigrate(*set, standby_only)) {
      return Answer(std::move(done), *refused);
    }
    set->reaching = true;
    PeerReachRequest request = spec.reach;
    request.exclude_direct = request.exclude_direct || spec.relay_only || set->options.relay_only;
    const uint64_t token = NextId();
    const std::string peer_id = set->peer_id;
    Defer([self = shared_from_this(), id, token, peer_id, request, within, standby_only,
           done = std::move(done)]() mutable {
      self->port->Open(peer_id, request, pp::amp::ChannelClass::RealtimeControl, within,
                       self->Handlers(token, Role::Control),
                       [weak = self->weak_from_this(), id, token, standby_only,
                        done = std::move(done)](MeshPortOpenRoe opened) mutable {
                         if (auto impl = weak.lock()) {
                           impl->OnReachedControlOpened(id, token, standby_only, std::move(done), std::move(opened));
                         }
                       });
    });
  }

  void OnReachedControlOpened(const uint64_t id, const uint64_t token, const bool standby_only, LivePathDone done,
                              MeshPortOpenRoe opened) {
    Locked lock(*this);
    Set* set = FindSet(id);
    if (set) {
      set->reaching = false;
    }
    if (!opened) {
      return Answer(std::move(done), FromPort(opened.error(), "reach"));
    }
    MeshPortChannel channel = std::move(opened.value());
    const auto refuse = [&](const LivePathFailure& failure) {
      CloseQuietSlot(channel.channel.session);
      Answer(std::move(done), failure);
    };
    if (!set) {
      return refuse(Fail(LivePathErr::Closed, "live paths: the set is gone"));
    }
    if (auto refused = CannotMigrate(*set, standby_only)) {
      return refuse(*refused);
    }
    if (auto refused = CannotTake(*set, channel.channel.link, channel.kind)) {
      return refuse(*refused);
    }
    StartCandidate(*set, channel.channel.link, channel.kind, std::move(done), standby_only,
                   Channel{token, std::move(channel.channel.session), true});
  }

  /**
   * The candidate's link went away (a punched link lost the dual-dial election): it cannot be tried again, so the
   * auto-upgrade backoff must not keep the driver off the link that won.
   */
  void AbandonMigrationLinkLost(Set& set, const std::string& why) {
    set.next_auto_upgrade = {};
    AbandonMigration(set, LivePathErr::Closed, why);
  }

  /** A candidate channel's open failed: as a lost link when its link went. */
  void AbandonCandidateOpen(Set& set, const pp::amp::PortOpenFailure& failure, const char* what) {
    const std::string why = std::string(what) + " (" + failure.message + ")";
    if (failure.GetCode() == pp::amp::PortOpenErr::LinkGone || PathLinkMissing(set, *set.candidate)) {
      AbandonMigrationLinkLost(set, why);
      return;
    }
    AbandonMigration(set, ErrOf(failure.GetCode()), why);
  }

  /** Drop the candidate; the set stays on its active path. */
  void AbandonMigration(Set& set, const LivePathErr err, const std::string& why) {
    Log().info << "live paths: migrate abandoned set=" << set.id << " reason=" << why;
    if (set.candidate) {
      DropPath(*set.candidate);
      set.candidate.reset();
    }
    if (set.migration) {
      if (set.migration->done) {
        Answer(std::move(set.migration->done), Fail(err, "live paths: migrate: " + why));
      }
      set.migration.reset();
    }
  }

  /** The candidate's media flows: a migration switches onto it, a `path_add` keeps it as the standby. */
  void CompleteCandidate(Set& set) {
    if (set.migration && set.migration->standby_only) {
      AdoptCandidateAsStandby(set);
    } else {
      SwitchToCandidate(set);
    }
  }

  /** The added path becomes the warm standby; TX stays. */
  void AdoptCandidateAsStandby(Set& set) {
    LivePathDone done;
    if (set.migration) {
      done = std::move(set.migration->done);
      set.migration.reset();
    }
    Path added = std::move(*set.candidate);
    set.candidate.reset();
    added.last_rx = NowMs();
    if (set.standby) {
      DropPath(*set.standby);
    }
    Log().info << "live paths: standby added set=" << set.id << " path_gen=" << added.gen
               << " path=" << PeerLinkKindName(added.kind);
    set.standby = std::move(added);
    if (done) {
      Defer([done = std::move(done)]() { done(LivePathRoe()); });
    }
  }

  /** Candidate → active, active → retiring. TX follows at once; RX already takes every path. */
  void SwitchToCandidate(Set& set) {
    const bool drove = set.migration && set.migration->initiator;
    LivePathDone done;
    if (set.migration) {
      done = std::move(set.migration->done);
      set.migration.reset();
    }
    if (set.Reconnecting()) {
      // The active path is the lost one's empty placeholder: nothing to drain or release.
      Log().info << "live paths: reconnected set=" << set.id << (set.path_lost_notify_at ? " (quiet rebind)" : "");
      set.reconnect_deadline = {};
      set.path_lost_notify_at = {};
      set.retiring.reset();
    } else {
      set.retiring = std::move(set.active);
    }
    set.active = std::move(*set.candidate);
    set.candidate.reset();
    set.active.last_rx = NowMs();
    if (set.retiring && set.active.kind == PeerLinkKind::Relayed && IsDirect(set.retiring->kind)) {
      set.left_direct = set.retiring->link;
    }
    set.drove_switch = drove;
    set.switched_at = NowMs();
    set.rx_since_switch = false;
    set.release_sent = false;
    Log().info << "live paths: switched set=" << set.id << " path_gen=" << set.active.gen
               << " path=" << PeerLinkKindName(set.active.kind) << " driver=" << (drove ? 1 : 0);
    NotifyPathChanged(set);
    if (done) {
      Defer([done = std::move(done)]() { done(LivePathRoe()); });
    }
  }

  void NotifyPathChanged(const Set& set) {
    if (set.events.on_path_changed) {
      Defer([cb = set.events.on_path_changed, kind = set.active.kind, gen = set.active.gen]() { cb(kind, gen); });
    }
  }

  /** Responder: a `migrate` / `path_add` on a new control channel, still a placeholder. */
  void HandleMigrate(const uint64_t token, const LivePathMessage& message, const bool standby_only) {
    auto held_it = placeholders.find(token);
    if (held_it == placeholders.end()) {
      return;
    }
    Placeholder held = std::move(held_it->second);
    placeholders.erase(held_it);
    const uint32_t gen = message.path_gen;
    const auto reject = [&](const char* why) {
      Log().info << "live paths: migrate reject tag=" << LogKey(message.call_id) << " reason=" << why;
      (void)held.session->Send(Bytes(EncodeLivePathMigrateAck(false, gen, why)));
      CloseQuietSlot(held.session);
    };
    // The set the message names, live, of the same peer (a stranger who learned the call id moves nothing).
    Set* target = nullptr;
    for (auto& [_, set] : sets) {
      if (set->options.tag == message.call_id && set->phase == Phase::Ready && set->peer_id == held.peer_id &&
          (!set->inbound || set->accepted)) {
        target = set.get();
        break;
      }
    }
    if (!target) {
      return reject("no live call");
    }
    if (message.media_epoch != target->options.media_epoch) {
      return reject("media_epoch");
    }
    if (target->retiring || (target->migration && !target->migration->initiator)) {
      return reject("busy");
    }
    if (gen != target->active.gen + 1) {
      return reject("path_gen");
    }
    // Fresh channels on a link this set already holds a path on: the peer has let the old ones go, and their close is
    // still on the way (Amp keeps no order across a link's channels): the new ones replace them, rather than being
    // refused for a path the peer no longer has.
    if (standby_only && held.link == target->active.link) {
      return reject("same path"); // a standby where the active one is: nothing to add
    }
    if (standby_only && target->standby && held.link != target->standby->link) {
      return reject("standby present");
    }
    if (target->options.relay_only && held.kind != PeerLinkKind::Relayed) {
      return reject("relay only");
    }
    if (target->migration && target->migration->initiator) {
      // Both ends started one at once: the glare winner's goes ahead (offerer, then PeerId).
      if (LocalWins(*target)) {
        return reject("busy");
      }
      AbandonMigration(*target, LivePathErr::PeerRefused, "yielded to the peer's migration");
    }
    if (target->standby && held.link == target->standby->link) {
      DropPath(
          *target->standby); // the peer's fresh channels on that link replace the warm ones (its close comes later)
      target->standby.reset();
    }
    Path candidate;
    candidate.link = held.link;
    candidate.kind = held.kind;
    candidate.gen = gen;
    candidate.control = Channel{token, held.session, false};
    target->candidate = std::move(candidate);
    LivePathsImpl::Set::Migration migration;
    migration.initiator = false;
    migration.deadline = NowMs() + Ms(limits.migrate_timeout);
    migration.standby_only = standby_only;
    target->migration = std::move(migration);
    (void)held.session->Send(Bytes(EncodeLivePathMigrateAck(true, gen)));
    Log().info << "live paths: migrate accept set=" << target->id << " path_gen=" << gen;
  }

  /** Initiator: the responder's answer on the candidate's control channel; then the media. */
  void HandleMigrateAck(Set& set, const Path* path, const LivePathMessage& message) {
    if (!set.candidate || path != &*set.candidate || !set.migration || !set.migration->initiator) {
      return;
    }
    if (!message.ok) {
      return AbandonMigration(set, LivePathErr::PeerRefused, "peer refused (" + message.error + ")");
    }
    if (PathLinkMissing(set, *set.candidate)) {
      return AbandonMigrationLinkLost(set, "candidate link lost");
    }
    const uint64_t token = NextId();
    const uint64_t id = set.id;
    const uint32_t gen = set.candidate->gen;
    const pp::amp::LinkHandle link = set.candidate->link;
    const auto remaining = std::chrono::milliseconds(std::max<int64_t>(set.migration->deadline - NowMs(), 0));
    Defer([self = shared_from_this(), id, gen, token, link, remaining]() {
      self->port->Open(link, pp::amp::ChannelClass::Realtime, remaining, self->Handlers(token, Role::Media),
                       [weak = self->weak_from_this(), id, gen, token](MeshPortOpenRoe opened) {
                         if (auto impl = weak.lock()) {
                           impl->OnCandidateMediaOpened(id, gen, token, std::move(opened));
                         }
                       });
    });
  }

  void OnCandidateMediaOpened(const uint64_t id, const uint32_t gen, const uint64_t token, MeshPortOpenRoe opened) {
    Locked lock(*this);
    Set* set = PendingCandidate(id, gen);
    if (!set || set->candidate->media) {
      if (opened) {
        CloseQuietSlot(opened.value().channel.session);
      }
      return;
    }
    if (!opened) {
      AbandonCandidateOpen(*set, opened.error(), "candidate media channel refused");
      return;
    }
    set->candidate->media = Channel{token, std::move(opened.value().channel.session), true};
    CompleteCandidate(*set);
  }

  /** Responder: the driver releases the old path. */
  void HandlePathRelease(Set& set, const Path* path, const LivePathMessage& message) {
    if (path != &set.active) {
      return;
    }
    if (set.retiring && set.retiring->gen == message.path_gen) {
      KeepRetiringAsStandby(set);
    }
    (void)SendOn(set.active.control, EncodeLivePathRelease(/*ack=*/true, message.path_gen));
  }

  /** Initiator: the release is acknowledged. */
  void HandlePathReleaseAck(Set& set, const Path* path, const LivePathMessage& message) {
    if (path != &set.active || !set.retiring) {
      return;
    }
    if (set.retiring->gen == message.path_gen) {
      KeepRetiringAsStandby(set);
    }
  }

  /**
   * The released path stays as the warm standby (channels bound, slow heartbeat) rather than closing. One
   * standby; a relayed one is preferred: it survives NAT and network changes.
   */
  void KeepRetiringAsStandby(Set& set) {
    Path released = std::move(*set.retiring);
    set.retiring.reset();
    const bool keep =
        !PathLinkMissing(set, released) &&
        (!set.standby || (released.kind == PeerLinkKind::Relayed && set.standby->kind != PeerLinkKind::Relayed));
    if (!keep) {
      DropPath(released);
      Log().info << "live paths: path released set=" << set.id << " path_gen=" << released.gen;
      return;
    }
    if (set.standby) {
      DropPath(*set.standby);
    }
    released.last_rx = NowMs();
    Log().info << "live paths: path released to standby set=" << set.id << " path_gen=" << released.gen
               << " path=" << PeerLinkKindName(released.kind);
    set.standby = std::move(released);
  }

  /**
   * The active path died right after a switch while the path the set left is still retiring: TX goes back onto it
   * (a punched link lost to the dual-dial election a moment after the call moved onto it).
   */
  void FallBackToRetiring(Set& set, const std::string& why) {
    Path dead = std::move(set.active);
    set.active = std::move(*set.retiring);
    set.retiring.reset();
    set.active.last_rx = NowMs();
    set.failed_over_at = NowMs();
    set.release_sent = false;
    // The dead link is gone, so nothing to ping-pong with: another direct link (the election's winner) may be taken.
    set.next_auto_upgrade = {};
    DropPath(dead);
    Log().warning << "live paths: back onto the path it left set=" << set.id << " reason=" << why
                  << " path_gen=" << set.active.gen << " path=" << PeerLinkKindName(set.active.kind);
    NotifyPathChanged(set);
  }

  /** TX onto the standby at once (its channels are bound; RX takes every path). */
  void FailOverToStandby(Set& set, const std::string& why) {
    set.failed_over_at = NowMs();
    Path old_active = std::move(set.active);
    set.active = std::move(*set.standby);
    set.standby.reset();
    set.active.last_rx = NowMs();
    if (set.active.kind == PeerLinkKind::Relayed && IsDirect(old_active.kind)) {
      set.left_direct = old_active.link;
    }
    Log().warning << "live paths: failover set=" << set.id << " reason=" << why
                  << " to=" << PeerLinkKindName(set.active.kind) << " path_gen=" << set.active.gen;
    if (!PathLinkMissing(set, old_active)) {
      old_active.last_rx = NowMs();
      set.standby = std::move(old_active); // silent, not gone: it may come back
    } else {
      DropPath(old_active);
    }
    NotifyPathChanged(set);
  }

  /**
   * The set lost its last path. It stays ready on an empty active path for the reconnect window; a migration onto a
   * new link brings it back.
   */
  void EnterPathLost(Set& set, const std::string& why) {
    if (set.Reconnecting()) {
      return;
    }
    set.bye_await_deadline = {};
    const PeerLinkKind lost_kind = set.active.kind;
    const pp::amp::LinkHandle lost_link = set.active.link;
    Path lost;
    lost.gen = set.active.gen; // the next path is gen + 1
    DropPath(set.active);
    set.active = std::move(lost);
    const int64_t window =
        set.options.reconnect_window ? set.options.reconnect_window->count() : Ms(limits.reconnect_window);
    set.reconnect_deadline = NowMs() + window;
    Log().warning << "live paths: path lost set=" << set.id << " reason=" << why << " — reconnecting (window " << window
                  << "ms)";
    const std::optional<pp::amp::LinkHandle> other = QuietRebindTarget(set, lost_kind, lost_link);
    if (!other) {
      NotifyPathLost(set);
      return;
    }
    // The peer is still connected on another link: the driver moves the set there now, and nobody hears of the loss
    // unless that fails to land within the grace.
    set.path_lost_notify_at = NowMs() + kLivePathQuietRebindGraceMs;
    const bool drive = LocalWins(set);
    Log().info << "live paths: quiet rebind set=" << set.id << " drive=" << (drive ? 1 : 0);
    if (drive) {
      BeginMigrationLocked(
          set, *other,
          [id = set.id](LivePathRoe moved) {
            if (!moved) {
              Log().info << "live paths: quiet rebind failed set=" << id << " (" << moved.error().message << ")";
            }
          },
          /*standby_only=*/false);
    }
  }

  void NotifyPathLost(Set& set) {
    set.path_lost_notify_at = {};
    if (set.events.on_path_lost) {
      Defer(set.events.on_path_lost);
    }
  }

  /**
   * A Connected link to the peer other than `lost_link` and the direct link the set left: the lost path's kind first.
   * A relay-only set takes relayed links only (a quiet rebind once could land it on a direct one).
   */
  std::optional<pp::amp::LinkHandle> QuietRebindTarget(const Set& set, const PeerLinkKind lost_kind,
                                                       const pp::amp::LinkHandle lost_link) const {
    if (set.peer_id.empty()) {
      return std::nullopt;
    }
    const bool relayed_first = lost_kind == PeerLinkKind::Relayed;
    const auto links = guest.LinksOfPeer(set.peer_id);
    for (const bool want_relayed : {relayed_first, !relayed_first}) {
      if (!want_relayed && set.options.relay_only) {
        continue;
      }
      for (const auto& snap : links) {
        const bool relayed = snap.transport == pp::amp::TransportClass::Carrier;
        if (relayed == want_relayed && snap.handle != lost_link && snap.handle != set.left_direct) {
          return snap.handle;
        }
      }
    }
    return std::nullopt;
  }

  /** Heartbeat on a path's control channel, at most every `every_ms`. */
  void MaybeHeartbeat(Path& path, const int64_t now, const int64_t every_ms, const bool active) {
    if (!path.control || (path.last_hb_tx && now - *path.last_hb_tx < every_ms) ||
        path.kind == silenced_kind_for_test.load(std::memory_order_relaxed)) {
      return;
    }
    path.last_hb_tx = now;
    (void)SendOn(path.control, EncodeLivePathHeartbeat(active));
  }

  /**
   * A relayed set whose peer is now reachable over a direct link (a punch landed, or it dialed us) moves there — the
   * glare winner starts it; never back onto the direct link it left.
   */
  void MaybeAutoUpgrade(Set& set, const int64_t now) {
    if (!set.auto_upgrade || set.options.relay_only || set.active.kind != PeerLinkKind::Relayed || set.migration ||
        set.candidate || set.retiring || set.reaching || (set.next_auto_upgrade && now < *set.next_auto_upgrade) ||
        set.peer_id.empty()) {
      return;
    }
    std::optional<pp::amp::LinkHandle> direct;
    for (const auto& snap : guest.LinksOfPeer(set.peer_id)) {
      if (snap.transport != pp::amp::TransportClass::Carrier && snap.handle != set.active.link &&
          snap.handle != set.left_direct) {
        direct = snap.handle;
        break;
      }
    }
    if (!direct || !LocalWins(set)) {
      return;
    }
    set.next_auto_upgrade = now + set.auto_upgrade_backoff_ms;
    Log().info << "live paths: direct link up for relayed set=" << set.id << " — migrating";
    BeginMigrationLocked(set, *direct, {}, /*standby_only=*/false);
  }

  /** IO tick, under `mu`: one ready set's paths — word wait, links, failover, heartbeats, migration, release. */
  void TickPaths(Set& set, const int64_t now) {
    MaybeEndByeAwait(set, now);
    if (set.standby && PathLinkMissing(set, *set.standby)) {
      Log().info << "live paths: standby link gone set=" << set.id;
      DropPath(*set.standby);
      set.standby.reset();
    }
    if (set.retiring && !set.candidate && !set.Reconnecting() && PathLinkMissing(set, set.active) &&
        !PathLinkMissing(set, *set.retiring)) {
      FallBackToRetiring(set, "active link lost");
    }
    if (!set.candidate && !set.retiring) {
      CheckActivePath(set, now);
    }
    MaybeHeartbeat(set.active, now, Ms(limits.active_heartbeat), true);
    if (set.standby) {
      MaybeHeartbeat(*set.standby, now, Ms(limits.standby_heartbeat), false);
    }
    MaybeAutoUpgrade(set, now);
    if (set.migration && !TickMigration(set, now)) {
      return; // abandoned
    }
    if (set.retiring) {
      TickRetiring(set, now);
    }
  }

  LiveFailoverInput FailoverInput(const Set& set, const int64_t now) const {
    LiveFailoverInput in;
    in.active_link_lost = PathLinkMissing(set, set.active);
    in.active_silence_ms = MsSince(now, set.active.last_rx);
    in.peer_heartbeats = set.peer_heartbeats;
    in.have_standby = set.standby.has_value();
    in.standby_link_alive = set.standby && !PathLinkMissing(set, *set.standby);
    in.standby_silence_ms = set.standby ? MsSince(now, set.standby->last_rx) : 0;
    if (set.failed_over_at) {
      in.since_failover_ms = MsSince(now, set.failed_over_at);
    }
    in.awaiting_bye = set.bye_await_deadline.has_value();
    in.silence_failover_ms = Ms(limits.active_silence_failover);
    in.silence_lost_ms = Ms(limits.active_silence_lost);
    return in;
  }

  /** The active path lost or silent — onto the standby, or the set has no path left. */
  void CheckActivePath(Set& set, const int64_t now) {
    const LiveFailoverInput in = FailoverInput(set, now);
    if (ShouldFailOverToStandby(in)) {
      FailOverToStandby(set, in.active_link_lost ? "active link lost" : "active path silent");
    } else if (!set.Reconnecting() && ShouldEnterPathLost(in)) {
      EnterPathLost(set, in.active_link_lost ? "active link lost, no standby" : "active path silent, no standby");
    }
  }

  /** The candidate's link and deadline (the channels open through the port). False: abandoned. */
  bool TickMigration(Set& set, const int64_t now) {
    if (!set.candidate || PathLinkMissing(set, *set.candidate)) {
      AbandonMigrationLinkLost(set, "candidate link lost");
      return false;
    }
    if (now >= set.migration->deadline) {
      AbandonMigration(set, LivePathErr::Timeout, "timed out");
      return false;
    }
    return true;
  }

  /** Make-before-break: release (driver) or drop the path the set left. */
  void TickRetiring(Set& set, const int64_t now) {
    LiveRetiringInput in;
    in.link_lost = PathLinkMissing(set, *set.retiring);
    in.since_switch_ms = MsSince(now, set.switched_at);
    in.drove_switch = set.drove_switch;
    in.release_sent = set.release_sent;
    in.can_send = static_cast<bool>(set.active.control);
    in.rx_since_switch = set.rx_since_switch;
    switch (DecideLiveRetiring(in)) {
      case LiveRetiringAction::Drop:
        DropPath(*set.retiring);
        set.retiring.reset();
        return;
      case LiveRetiringAction::Keep:
        return;
      case LiveRetiringAction::SendRelease:
        set.release_sent = SendOn(set.active.control, EncodeLivePathRelease(/*ack=*/false, set.retiring->gen));
        return;
    }
  }

  /** IO tick: every set's deadlines and (ready sets) paths. Runs again soon while anything is held. */
  std::chrono::milliseconds Tick() {
    Locked lock(*this);
    const int64_t now = NowMs();
    for (auto it = placeholders.begin(); it != placeholders.end();) {
      if (now >= it->second.deadline) {
        CloseQuietSlot(it->second.session);
        it = placeholders.erase(it);
      } else {
        ++it;
      }
    }
    std::vector<std::pair<uint64_t, LivePathsGone>> gone;
    for (auto& [id, set] : sets) {
      switch (set->phase) {
        case Phase::Opening:
        case Phase::Closed:
          break; // the port bounds the open
        case Phase::Control:
          if (PathLinkMissing(*set, set->active)) {
            gone.emplace_back(id, LivePathsGone::LinkLost);
          } else if (Reached(set->ready_deadline, now)) {
            gone.emplace_back(id, LivePathsGone::Timeout);
          }
          break;
        case Phase::Ready:
          TickPaths(*set, now);
          if (set->Reconnecting()) {
            if (Reached(set->path_lost_notify_at, now)) {
              Log().info << "live paths: quiet rebind did not land set=" << id;
              NotifyPathLost(*set);
            }
            if (Reached(set->reconnect_deadline, now)) {
              gone.emplace_back(id, LivePathsGone::ReconnectWindow);
            }
          }
          break;
      }
    }
    for (const auto& [id, why] : gone) {
      GoneLocked(id, why,
                 why == LivePathsGone::ReconnectWindow ? "no path within the reconnect window"
                 : why == LivePathsGone::LinkLost      ? "peer link lost"
                                                       : "not ready in time");
    }
    return sets.empty() && placeholders.empty() ? pp::amp::AmpGuest::kIoTickIdle : std::chrono::milliseconds(0);
  }

  /** Amp's link events, on the lane: a direct link to a relayed set's peer came up. */
  void OnLinkEvent(const pp::amp::LinkEvent& event) {
    if (event.kind != pp::amp::LinkEvent::Kind::Connected || event.transport == pp::amp::TransportClass::Carrier ||
        event.peer_id.empty()) {
      return;
    }
    const PeerLinkKind kind =
        event.path_kind == pp::amp::LinkPathKind::Punched ? PeerLinkKind::Punched : PeerLinkKind::Direct;
    Locked lock(*this);
    for (auto& [_, set] : sets) {
      if (set->peer_id == event.peer_id && set->phase == Phase::Ready && set->active.kind == PeerLinkKind::Relayed &&
          !set->options.relay_only && set->events.on_direct_available) {
        Defer([cb = set->events.on_direct_available, link = event.handle, kind]() { cb(link, kind); });
      }
    }
  }

  // ---- the rest of a set's calls -----------------------------------------------------------------------------------

  LivePathRoe Send(const uint64_t id, std::vector<uint8_t> frame) {
    const auto header = DecodeMediaDataFrameHeader(std::span<const uint8_t>(frame.data(), frame.size()));
    if (!header) {
      return Fail(LivePathErr::BadRequest, "live paths: not a media frame");
    }
    const bool audio = header->channel_type == MediaChannelType::Forward;
    std::shared_ptr<pp::amp::ChannelSession> session;
    {
      std::lock_guard lock(mu);
      if (stopped.load(std::memory_order_acquire)) {
        return Fail(LivePathErr::NotStarted, "live paths: stopped");
      }
      const Set* set = FindSet(id);
      if (!set || set->phase != Phase::Ready) {
        return Fail(LivePathErr::NotReady, "live paths: not ready");
      }
      if (!set->active.media) {
        if (set->bye_await_deadline) {
          return LivePathRoe(); // the peer closed the media channel; its word may follow — dropped quietly
        }
        return Fail(LivePathErr::NotReady, "live paths: no path to send on");
      }
      if (set->active.kind == silenced_kind_for_test.load(std::memory_order_relaxed)) {
        return LivePathRoe(); // test: this path went quiet
      }
      session = set->active.media.session;
    }
    // The session is the lane's: the enqueue runs there, posted from the sender's thread, and not under this
    // lock (a failed write closes the channel at once).
    auto framed = std::make_shared<std::vector<uint8_t>>(std::move(frame));
    const pp::amp::TrafficClass cls = MediaTrafficClassOf(header->channel_id, header->channel_type);
    if (!frame_poster.Post(guest, MediaLaneQueueOf(header->channel_id, audio), [session, framed, cls] {
          return static_cast<bool>(session->Send(std::move(*framed), cls));
        })) {
      return Fail(LivePathErr::Busy, "live paths: send queue full");
    }
    return LivePathRoe();
  }

  void SendControl(const uint64_t id, const std::vector<uint8_t>& message) {
    Locked lock(*this);
    Set* set = FindSet(id);
    if (set && set->active.control) {
      (void)set->active.control.session->Send(message);
    }
  }

  LivePathState State(const uint64_t id) const {
    std::lock_guard lock(mu);
    LivePathState state;
    const Set* set = FindSet(id);
    if (!set) {
      return state;
    }
    state.phase = set->phase;
    state.peer_id = set->peer_id;
    state.tag = set->options.tag;
    state.inbound = set->inbound;
    state.accepted = set->accepted;
    state.relay_only = set->options.relay_only;
    state.active_kind = set->active.kind;
    state.active_gen = set->active.gen;
    state.active_link = set->active.link;
    state.candidate = set->candidate.has_value();
    state.standby = set->standby.has_value();
    state.standby_kind = set->standby ? set->standby->kind : PeerLinkKind::Unknown;
    state.reconnecting = set->Reconnecting();
    state.retiring = set->retiring.has_value();
    return state;
  }

  std::optional<pp::amp::LinkSendBudget> SendBudget(const uint64_t id) const {
    pp::amp::LinkHandle link{};
    {
      std::lock_guard lock(mu);
      const Set* set = FindSet(id);
      if (!set || stopped.load(std::memory_order_acquire) || !set->active.link.valid()) {
        return std::nullopt;
      }
      link = set->active.link;
    }
    return guest.SendBudget(link); // published: never under the io lock, nor this lock
  }

  LivePathCounters Counters(const uint64_t id) const {
    pp::amp::LinkHandle link{};
    {
      std::lock_guard lock(mu);
      const Set* set = FindSet(id);
      if (!set || stopped.load(std::memory_order_acquire) || !set->active.link.valid()) {
        return {};
      }
      link = set->active.link;
    }
    // What the lane published: never under the io lock, nor this lock (the lane takes it in link callbacks).
    const auto stats = guest.PublishedConnectionStats(link);
    if (!stats) {
      return {};
    }
    return LivePathCounters{.available = true,
                            .link_id = link.id.value,
                            .reliable_sent = stats->reliable_sent,
                            .retransmits = stats->retransmits,
                            .srtt_ms = stats->srtt_ms};
  }

  void SetAutoUpgrade(const uint64_t id, const bool on, const std::chrono::milliseconds backoff) {
    Locked lock(*this);
    if (Set* set = FindSet(id)) {
      set->auto_upgrade = on;
      set->auto_upgrade_backoff_ms = std::max<int64_t>(backoff.count(), 0);
    }
  }

  void Migrate(const uint64_t id, const pp::amp::LinkHandle link, LivePathDone done, const bool standby_only) {
    Locked lock(*this);
    Set* set = FindSet(id);
    if (!set) {
      return Answer(std::move(done), Fail(LivePathErr::Closed, "live paths: the set is gone"));
    }
    BeginMigrationLocked(*set, link, std::move(done), standby_only);
  }

  // ---- lifecycle ---------------------------------------------------------------------------------------------------

  void Start() {
    std::weak_ptr<LivePathsImpl> weak = weak_from_this();
    tick_id = guest.AddIoDueTick([weak]() -> std::chrono::milliseconds {
      auto self = weak.lock();
      if (!self || self->stopped.load(std::memory_order_acquire)) {
        return pp::amp::AmpGuest::kIoTickIdle;
      }
      return self->Tick();
    });
    link_listener = guest.AddLinkEventListener([weak](const pp::amp::LinkEvent& event) {
      if (auto self = weak.lock(); self && !self->stopped.load(std::memory_order_acquire)) {
        self->OnLinkEvent(event);
      }
    });
  }

  void StopAll() {
    if (stopped.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    port->StopServing();
    guest.RemoveIoTick(tick_id);
    guest.RemoveLinkEventListener(link_listener);
    // The sets' sessions are the lane's: closed under the io lock, this lock taken inside it (the lane's order).
    guest.IoExecutor()->RunAndWait([this]() {
      Locked lock(*this);
      on_inbound = nullptr;
      for (auto& [_, held] : placeholders) {
        CloseQuietSlot(held.session);
      }
      placeholders.clear();
      std::vector<uint64_t> ids;
      for (const auto& [id, _] : sets) {
        ids.push_back(id);
      }
      for (const uint64_t id : ids) {
        Erase(id, Fail(LivePathErr::NotStarted, "live paths: stopped"));
      }
      lock.Release(); // the sets' dones answer first
      // Any done still pending — its call queued on the lane, which may never run it now — answers NotStarted here.
      dones.CloseAndAnswer(RefuseStopped);
    });
  }
};

// ---- LivePathSet --------------------------------------------------------------------------------------------------

namespace {

/** Run `fn(impl)` on the lane, if the service is still there. */
template <typename Fn>
void OnLane(const std::weak_ptr<LivePathsImpl>& weak, Fn fn) {
  if (auto impl = weak.lock()) {
    impl->Post([weak, fn = std::move(fn)]() mutable {
      if (auto self = weak.lock()) {
        fn(*self);
      }
    });
  }
}

/**
 * The same for a call with a `done`: answered NotStarted when the service is stopped (or gone) before the call runs.
 * The done is held until answered (v11.4.1): a call still queued on the lane when the service stops is answered
 * NotStarted by the stop, even when the runtime stops draining its lane.
 */
template <typename Fn>
void OnLaneOrRefuse(const std::weak_ptr<LivePathsImpl>& weak, LivePathDone done, Fn fn) {
  auto impl = weak.lock();
  if (!impl || impl->stopped.load(std::memory_order_acquire)) {
    if (done) {
      RefuseStopped(done);
    }
    return;
  }
  std::optional<LivePathDone> held = impl->HoldDone(std::move(done));
  if (!held) {
    return; // stopped meanwhile: answered at once
  }
  impl->guest.PostToIo([weak, done = std::move(*held), fn = std::move(fn)]() mutable {
    auto self = weak.lock();
    if (!self || self->stopped.load(std::memory_order_acquire)) {
      if (done) {
        done(Fail(LivePathErr::NotStarted, "live paths: stopped"));
      }
      return;
    }
    fn(*self, std::move(done));
  });
}

} // namespace

void LivePathSet::Accept(LivePathSetOptions options, LivePathEvents events) {
  OnLane(service_, [id = id_, options = std::move(options), events = std::move(events)](LivePathsImpl& impl) mutable {
    impl.Accept(id, std::move(options), std::move(events));
  });
}

void LivePathSet::OpenMedia(LivePathDone done) {
  OnLaneOrRefuse(service_, std::move(done),
                 [id = id_](LivePathsImpl& impl, LivePathDone answer) { impl.OpenMedia(id, std::move(answer)); });
}

void LivePathSet::AddStandby(LivePathSpec spec, const std::chrono::milliseconds within, LivePathDone done) {
  OnLaneOrRefuse(service_, std::move(done),
                 [id = id_, spec = std::move(spec), within](LivePathsImpl& impl, LivePathDone answer) {
                   impl.ReachThenMigrate(id, spec, within, std::move(answer), /*standby_only=*/true);
                 });
}

void LivePathSet::MigrateTo(LivePathSpec spec, const std::chrono::milliseconds within, LivePathDone done) {
  OnLaneOrRefuse(service_, std::move(done),
                 [id = id_, spec = std::move(spec), within](LivePathsImpl& impl, LivePathDone answer) {
                   impl.ReachThenMigrate(id, spec, within, std::move(answer), /*standby_only=*/false);
                 });
}

void LivePathSet::MigrateTo(const pp::amp::LinkHandle link, LivePathDone done) {
  OnLaneOrRefuse(service_, std::move(done), [id = id_, link](LivePathsImpl& impl, LivePathDone answer) {
    impl.Migrate(id, link, std::move(answer), /*standby_only=*/false);
  });
}

void LivePathSet::AddStandby(const pp::amp::LinkHandle link, LivePathDone done) {
  OnLaneOrRefuse(service_, std::move(done), [id = id_, link](LivePathsImpl& impl, LivePathDone answer) {
    impl.Migrate(id, link, std::move(answer), /*standby_only=*/true);
  });
}

void LivePathSet::SetAutoUpgrade(const bool on, const std::chrono::milliseconds backoff) {
  OnLane(service_, [id = id_, on, backoff](LivePathsImpl& impl) { impl.SetAutoUpgrade(id, on, backoff); });
}

LivePathRoe LivePathSet::Send(std::vector<uint8_t> frame) const {
  auto impl = service_.lock();
  if (!impl) {
    return Fail(LivePathErr::NotStarted, "live paths: gone");
  }
  return impl->Send(id_, std::move(frame));
}

void LivePathSet::SendControl(std::vector<uint8_t> message) {
  OnLane(service_, [id = id_, message = std::move(message)](LivePathsImpl& impl) { impl.SendControl(id, message); });
}

LivePathState LivePathSet::State() const {
  auto impl = service_.lock();
  return impl ? impl->State(id_) : LivePathState{};
}

std::optional<pp::amp::LinkSendBudget> LivePathSet::SendBudget() const {
  auto impl = service_.lock();
  return impl ? impl->SendBudget(id_) : std::nullopt;
}

LivePathCounters LivePathSet::Counters() const {
  auto impl = service_.lock();
  return impl ? impl->Counters(id_) : LivePathCounters{};
}

void LivePathSet::Close(const bool say_bye) {
  OnLane(service_, [id = id_, say_bye](LivePathsImpl& impl) { impl.Close(id, say_bye); });
}

// ---- LivePaths ----------------------------------------------------------------------------------------------------

std::shared_ptr<LivePaths> LivePaths::Create(const pp::amp::AmpGuest& guest, std::shared_ptr<LivePathPort> port,
                                             Options options) {
  if (!port) {
    return nullptr;
  }
  std::shared_ptr<LivePaths> paths(new LivePaths());
  paths->impl_ = std::make_shared<LivePathsImpl>(guest, std::move(port), options, EffectiveLimits(MeshRole::Desktop));
  paths->impl_->Start();
  return paths;
}

std::shared_ptr<LivePaths> LivePaths::Create(const pp::amp::AmpGuest& guest, std::shared_ptr<LivePathPort> port) {
  return Create(guest, std::move(port), Options{});
}

std::shared_ptr<LivePaths> LivePaths::Create(pp::amp::AmpRuntime& runtime, std::shared_ptr<LivePathPort> port,
                                             Options options) {
  return Create(runtime.Guest(), std::move(port), std::move(options));
}

std::shared_ptr<LivePaths> LivePaths::Create(pp::amp::AmpRuntime& runtime, std::shared_ptr<LivePathPort> port) {
  return Create(runtime.Guest(), std::move(port), Options{});
}

std::shared_ptr<LivePaths> LivePaths::Create(MeshConnectivity& connectivity, Options options) {
  MeshHost* mesh = connectivity.Mesh();
  const std::optional<pp::amp::AmpGuest> guest = mesh ? mesh->AmpGuest() : std::nullopt;
  if (!guest) {
    return nullptr;
  }
  if (!IsLivePathProtocol(options.protocol)) {
    return nullptr;
  }
  auto port = MeshLivePathPort(connectivity.Port(options.protocol.protocol_id, options.protocol.policies));
  if (!port) {
    return nullptr;
  }
  std::shared_ptr<LivePaths> paths(new LivePaths());
  paths->impl_ = std::make_shared<LivePathsImpl>(*guest, std::move(port), options,
                                                 mesh->Limits()); // the host's limits, its live timers included
  paths->impl_->Start();
  return paths;
}

LivePaths::~LivePaths() {
  Stop();
}

bool LivePaths::Serve(InboundHandler on_inbound) {
  if (!impl_ || impl_->stopped.load(std::memory_order_acquire) || !on_inbound) {
    return false;
  }
  {
    std::lock_guard lock(impl_->mu);
    impl_->on_inbound = std::move(on_inbound);
  }
  return impl_->port->Serve([weak = std::weak_ptr<LivePathsImpl>(impl_)](pp::amp::PortChannel channel) {
    if (auto impl = weak.lock()) {
      impl->OnInbound(std::move(channel));
    } else if (channel.session) {
      channel.session->Reset();
    }
  });
}

void LivePaths::StopServing() {
  if (!impl_) {
    return;
  }
  impl_->port->StopServing();
  std::lock_guard lock(impl_->mu);
  impl_->on_inbound = nullptr;
}

std::shared_ptr<LivePathSet> LivePaths::Open(const std::string& peer_id, const LivePathSpec& spec,
                                             LivePathSetOptions options, const std::chrono::milliseconds within,
                                             LivePathEvents events, LivePathDone on_control_open) {
  return impl_->Open(peer_id, spec, std::move(options), within, std::move(events), std::move(on_control_open));
}

void LivePaths::Stop() {
  if (impl_) {
    impl_->StopAll();
  }
}

bool LivePaths::Stopped() const {
  return !impl_ || impl_->stopped.load(std::memory_order_acquire);
}

size_t LivePaths::SetCount() const {
  std::lock_guard lock(impl_->mu);
  return impl_->sets.size();
}

void LivePaths::SetIgnorePathRequestsForTest(const bool ignore) {
  impl_->ignore_path_requests_for_test.store(ignore, std::memory_order_relaxed);
}

void LivePaths::SetSilencedKindForTest(const PeerLinkKind kind) {
  impl_->silenced_kind_for_test.store(kind, std::memory_order_relaxed);
}

size_t LivePaths::PlaceholderCountForTest() const {
  std::lock_guard lock(impl_->mu);
  return impl_->placeholders.size();
}

} // namespace pp::mesh
