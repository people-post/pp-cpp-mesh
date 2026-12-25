#include "mesh/l4/media_relay/client/MediaRelayClientCoordinator.h"

#include "mesh/l4/media_relay/MediaRelayPublishers.h"
#include "mesh/l4/media_relay/MediaRelayDataRepair.h"
#include "mesh/l4/media_relay/MediaRelayVideoLevels.h"

#include "mesh/l4/shared/ChannelSessionSlot.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"
#include "amp/link/IoLaneMutex.h"
#include "amp/L3/ChannelSession.h"
#include "mesh/l4/media_relay/MediaRelayFrames.h"
#include "common/LogText.h"
#include "common/ValueJson.h"
#include "mesh/shared/AmpChannelOpen.h"
#include "mesh/shared/LaneFramePoster.h"
#include "common/Lifetime.h"
#include "common/Logger.h"
#include "crypto/Secret.h"
#include "mesh/shared/LogKey.h"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <unordered_set>
#include <utility>
#include <vector>
namespace pp::mesh {

namespace {

using Clock = std::chrono::steady_clock;

std::vector<uint8_t> JsonToBody(const std::string& json_utf8) {
  return std::vector<uint8_t>(json_utf8.begin(), json_utf8.end());
}

std::string BodyToJson(const std::vector<uint8_t>& body) {
  return std::string(body.begin(), body.end());
}

MediaRelayQuote ParseQuoteResponse(const common::Object& root) {
  MediaRelayQuote q;
  q.ok = root.getIf<bool>("ok").value_or(false);
  q.error = logging::LogOutsideText(root.getString("error").value_or("")); // the hop's words: one safe line
  q.quote_id = root.getString("quote_id").value_or("");
  q.a_up_bps = root.getIf<int64_t>("A_up").value_or(0);
  q.a_down_bps = root.getIf<int64_t>("A_down").value_or(0);
  q.b_up_bps = root.getIf<int64_t>("B_up").value_or(0);
  q.b_down_bps = root.getIf<int64_t>("B_down").value_or(0);
  q.pricing_mode = root.getString("mode").value_or("volunteer");
  q.rate = root.getIf<double>("rate").value_or(0.0);
  q.ceiling_bytes = root.getIf<int64_t>("ceiling_bytes").value_or(0);
  q.ceiling_amount = root.getIf<double>("ceiling_amount").value_or(0.0);
  q.video_levels = VideoLevelsFromJson(root, "video_levels");
  q.data = root.getIf<bool>("data").value_or(false);
  q.publishers = root.getIf<bool>("publishers").value_or(false);
  return q;
}

using Err = MediaRelayErr;
using Failure = MediaRelayFailure;

Failure Aborted() {
  return Failure::Of(Err::Aborted, "media-relay aborted");
}

/** A hop's refusal from its reply: classified by its code; the text only says more. */
Failure Refusal(const common::Object& root, const char* fallback) {
  const std::string text = logging::LogOutsideText(root.getString("error").value_or(""));
  return Failure::Of(MediaRelayErrFromCode(root.getString("code").value_or("")),
                     detail::AppendFrom("media-relay: refused", "hop", text.empty() ? std::string(fallback) : text));
}

/** A `bad_version` refusal whose versions include keyed seats (control v2): the relay serves them, and is never asked v1. */
bool ServesSeats(const common::Object& root) {
  if (const common::Array* list = root.getArray("supported_versions")) {
    for (const common::Value& item : list->elements) {
      if (const auto* version = std::get_if<int64_t>(&item); version && *version == kMediaRelaySeatWireVersion) {
        return true;
      }
    }
  }
  return false;
}

/** A quote of `request`'s terms: keyed (`name`, control v2), or older (`call_id`, v1). */
std::string QuoteJson(const MediaRelayQuoteRequest& request, const std::optional<MediaRelayName>& name) {
  common::Object req;
  req.set("v", int64_t{name ? kMediaRelaySeatWireVersion : kMediaRelayWireVersion});
  req.set("op", "quote");
  if (name) {
    req.set("name", MediaRelayNameText(*name));
  } else {
    req.set("call_id", request.session_id);
  }
  req.set("participants", int64_t{request.participants});
  req.set("want_up_bps", request.want_up_bps);
  req.set("want_down_bps", request.want_down_bps);
  req.set("video_levels", VideoLevelsToJson(request.video_levels));
  req.set("video_parallel", int64_t{request.video_parallel});
  if (request.data) {
    req.set("data", true); // an older relay reads no such field, and carries no data channel
  }
  if (request.publishers) {
    req.set("publishers", true); // an older relay reads no such field, and tells nothing
  }
  return common::DumpJson(req);
}

} // namespace

MediaRelayClientCoordinator::Failure MediaRelayClientCoordinator::WrapLinkFailure(const pp::amp::LinkFailure& link) {
  using LinkErr = pp::amp::LinkErr;
  // A hop of another link version needs an update, as one that answers `bad_version` does.
  const Err code = link.GetCode() == LinkErr::EndpointNotRegistered ? Err::HopNoEndpoint
                   : link.GetCode() == LinkErr::ChannelOpenFailed   ? Err::ChannelFailed
                   : link.GetCode() == LinkErr::VersionMismatch     ? Err::VersionMismatch
                                                                    : Err::LinkFailed;
  return Failure::Of(code, detail::AppendFrom("media-relay: hop link failed", "link", link.message));
}

namespace {

auto LaneLog() {
  return logging::getLogger("MediaRelayClient");
}

} // namespace

struct MediaRelayClientCoordinator::Impl {
  /** The hops' levels as they say them (MeshHost's); null: not kept. */
  std::atomic<PeerLoadBook*> loads{nullptr};
  pp::amp::AmpRuntime* runtime = nullptr;
  MediaRelayServer* local_server = nullptr;
  mutable std::mutex mu;
  std::atomic<bool> started{false};
  std::atomic<uint64_t> next_id{1};
  /** Seat handles: never reused in this client's life. */
  std::atomic<uint64_t> next_seat{1};
  /** Seat function calls running now (each with `mu` released): Detach and Stop wait them out. Guarded by `mu`. */
  size_t seat_calls = 0;
  /** Detach and Stop so far (guarded by `mu`): a seat whose function was asked before one of them is not taken. */
  uint64_t seat_cuts = 0;
  /** At most this many `key`s wait for the relay's answer; past it a Rekey sends nothing (NotRecorded). */
  static constexpr size_t kMaxKeysAwaitingRelay = 16;
  /** How long a `key` waits for the relay's answer (kMediaRelayRekeyWait; a test's own). */
  std::chrono::milliseconds rekey_wait{kMediaRelayRekeyWait};
  std::condition_variable seat_idle;
  /** Rekeys asked and not yet run, in call order (guarded by `mu`); a Stop answers them NotAttached. */
  struct RekeyAsk {
    MediaRelaySeatHandle seat;
    std::function<void(MediaRelayRekey)> done;
  };
  std::deque<RekeyAsk> rekey_asks_;
  /** Rekeys' answers waiting for the next io tick, delivered without `mu` (guarded by `mu`). */
  std::vector<std::function<void()>> rekey_dones_;
  /** Media frames dropped while the hop's data lane was not open (opening, or reopening after it ended). */
  std::atomic<uint64_t> lane_wait_drops{0};
  /** SendFrame's frames onto the data lane: posted to the io lane, never waiting for its turn. */
  MediaLanePosters frame_poster;
  /** Repairs the hop asks of our data channels (SetRepairHandler); kept across attaches. */
  std::function<void(uint16_t, std::vector<uint32_t>)> on_repair_;
  /** Who publishes in the session (SetPublisherHandler); kept across attaches. */
  std::function<void(uint32_t, bool)> on_publisher_;
  /** The publishers this client was told of in its current session; forgotten when the session ends. */
  std::unordered_set<uint32_t> publishers_held_;
  pp::amp::AmpRuntime::IoTickId io_tick_id = 0;
  /** PostIo(raw Impl*) — Invalidate on AbortInflight (Stop calls Abort). */
  pp::Lifetime deferred;
  /** IoTick — Invalidate only on Stop (survives mid-life Abort). */
  pp::Lifetime lifetime;

  struct ClientState {
    std::shared_ptr<pp::amp::ChannelSession> channel;
    /**
     * The data lane to the hop (kMediaRelayDataProtocolId) once it opened: media goes and comes there, and only
     * there. The control channel (`channel`) never carries media: while the lane is not open, media is dropped.
     */
    std::shared_ptr<pp::amp::ChannelSession> data_channel;
    /**
     * The attach is reported once its lane opened (`attach_done`, with `attach_result`), or failed: a hop that does
     * not serve the lane, or a lane not open by `attach_deadline`, fails it — no media path, not a usable hop.
     */
    AttachFinished attach_done;
    MediaRelayAttachResult attach_result;
    Clock::time_point attach_deadline{};
    /**
     * The lane is tried again while this attach lasts: an open that timed out (a busy hop, a lossy link), or a lane
     * that ended. `lane_retry_at` empty: no retry pending.
     */
    bool lane_opening = false;
    int lane_failures = 0;
    Clock::time_point lane_retry_at{};
    std::string hop_peer_key;
    std::string call_id;
    FrameHandler on_frame;
    bool reader_started = false;
    std::unordered_set<uint64_t> subscriptions;
    /** The seat taken (StartSeatAttach, AttachAsLocalSeat): none for an older attach. */
    MediaRelaySeatHandle seat{};
    /** The seat's function, until the seat goes (MEDIA_RELAY_SEATS.md); none for an older seat. */
    MediaRelaySeatFn seat_fn;
    int seat_version = 1;
    MediaRelayName seat_name{};
    /** The relay's PeerId as the link authenticated it (the seat function's argument). */
    std::string relay_peer_id;
    /** The seat is this node's own relay's (AttachAsLocalSeat). */
    bool local_seat = false;
    /**
     * Its `key`s sent and not yet answered by the relay, oldest first: the relay answers a seat's messages in order, so
     * its next `key` answer is the front's. One past its wait was answered NotRecorded (`done` empty) and stays until
     * the relay's late answer comes, so that the answers after it still meet their own keys.
     */
    struct SentKey {
      std::function<void(MediaRelayRekey)> done;
      Clock::time_point deadline{};
    };
    std::deque<SentKey> keys_sent;
  };
  /**
   * Registrations, not session state: they outlive every attach / detach of `client_` (features
   * register once at wiring — dropping them with the session disabled reattach-on-loss after the
   * first attach).
   */
  std::map<uint64_t, std::function<void(MediaRelayClientLoss)>> client_lost_observers_;
  uint64_t next_observer_token_ = 1;

  /** Session-end notices waiting for the next io tick (guarded by `mu`). */
  std::vector<std::function<void()>> pending_client_notices_;

  /**
   * Caller holds `mu`. Only queues: posting to the runtime here would take the runtime lock under
   * `mu` (the io tick takes them in the other order). Delivered by DeliverClientNotices.
   */
  void NotifyClientObserversLocked(MediaRelayClientLoss loss) {
    if (client_lost_observers_.empty()) {
      return;
    }
    std::vector<std::function<void(MediaRelayClientLoss)>> observers;
    for (const auto& [token, observer] : client_lost_observers_) {
      (void)token;
      observers.push_back(observer);
    }
    pending_client_notices_.push_back([observers = std::move(observers), loss]() {
      for (const auto& observer : observers) {
        observer(loss);
      }
    });
  }

  /** Io tick, without `mu`: run queued session-end notices. */
  void DeliverClientNotices() {
    std::vector<std::function<void()>> notices;
    {
      std::lock_guard lock(mu);
      notices.swap(pending_client_notices_);
    }
    for (const auto& notice : notices) {
      notice();
    }
  }

  /** One outbound quote or accept → attach bundle, until it finishes or is adopted as `client_`. */
  struct Session {
    MediaRelaySessionId id;
    MediaRelayBundleRole role = MediaRelayBundleRole::ClientQuote;
    MediaRelayBundlePhase phase = MediaRelayBundlePhase::Idle;
    Clock::time_point deadline{};
    std::string hop_peer_key;
    std::string call_id;
    std::string quote_id;
    std::string auth_stub;
    std::string session_token;
    std::shared_ptr<pp::amp::ChannelSession> channel;
    QuoteFinished on_quote;
    AttachFinished on_attach;
    FrameHandler on_frame;
    bool finished = false;
    bool local_cancel = false;
    /** A seat bundle (StartSeatAttach, or a keyed quote): its attach takes a handle. */
    bool seat_bundle = false;
    /** 2: keyed (control v2); 1: an older one (a keyed quote's fallback, or its attach). */
    int seat_version = 1;
    /** The caller's function, until the bundle ends. */
    MediaRelaySeatFn seat;
    /** A keyed bundle's name at its relay (the quote's answer; the attach names it again). */
    std::optional<MediaRelayName> seat_name;
    /** A keyed quote's request: its terms, and its fallback's id. */
    std::optional<MediaRelayQuoteRequest> request;
    /** Detach or Stop came while it was in flight: it ends Aborted, and its function is never called again. */
    bool cut = false;
    /**
     * The PeerId the link carrying `channel` was authenticated to, read at the bind (ChannelRelayPeerId): the seat
     * function's argument, so a key goes only on a channel to the relay it was made for. Empty: none was named.
     */
    std::string relay_peer_id;
  };

  std::unordered_map<uint64_t, std::unique_ptr<Session>> sessions;
  ClientState client_;

  /**
   * `lock` holds `mu`: call the seat function `fn` with `mu` released, counted (Detach and Stop wait for a running call
   * to return), then take `mu` again. The caller reads its state afresh after: anything may have moved meanwhile.
   */
  std::optional<MediaRelaySeatAnswer> CallSeat(std::unique_lock<std::mutex>& lock, const MediaRelaySeatFn& fn,
                                               const std::string& relay_peer_id, const MediaRelaySeatAsk ask) {
    if (!fn) {
      return std::nullopt;
    }
    const MediaRelaySeatFn call = fn; // the caller's copy may go while `mu` is released
    ++seat_calls;
    lock.unlock();
    std::optional<MediaRelaySeatAnswer> answer = call(relay_peer_id, ask);
    lock.lock();
    if (--seat_calls == 0) {
      seat_idle.notify_all();
    }
    return answer;
  }

  /** Requires `mu` (by `lock`). Wait until no seat function call runs (after CutSeatsLocked: none starts again). */
  void WaitSeatCalls(std::unique_lock<std::mutex>& lock) {
    seat_idle.wait(lock, [this] { return seat_calls == 0; });
  }

  /** Requires `mu`. Detach or Stop: no seat function is called again, a seat bundle in flight ends Aborted. */
  void CutSeatsLocked() {
    ++seat_cuts;
    for (auto& [_, session] : sessions) {
      if (session && session->seat_bundle) {
        session->seat = nullptr;
        session->cut = true;
      }
    }
    client_.seat_fn = nullptr;
  }

  /** Requires `mu`. `done(outcome)` on the next io tick, without `mu`. */
  void AnswerRekeyLocked(std::function<void(MediaRelayRekey)> done, const MediaRelayRekey outcome) {
    if (done) {
      rekey_dones_.push_back([done = std::move(done), outcome] { done(outcome); });
    }
  }

  /** Requires `mu`. The seat's channel ended before the relay answered its `key`s: each is NotRecorded, now. */
  void AnswerKeysSentLocked() {
    for (auto& sent : client_.keys_sent) {
      AnswerRekeyLocked(std::move(sent.done), MediaRelayRekey::NotRecorded);
    }
    client_.keys_sent.clear();
  }

  /** Requires `mu`. A `key` sent is still owed its answer (the tick must run to answer it at its wait). */
  bool KeyAwaitedLocked() const {
    return std::any_of(client_.keys_sent.begin(), client_.keys_sent.end(),
                       [](const ClientState::SentKey& sent) { return static_cast<bool>(sent.done); });
  }

  /** Io tick, without `mu`: the rekeys' answers. */
  void DeliverRekeyDones() {
    std::vector<std::function<void()>> dones;
    {
      std::lock_guard lock(mu);
      dones.swap(rekey_dones_);
    }
    for (const auto& done : dones) {
      done();
    }
  }

  /**
   * The PeerId the link carrying `channel_id` was authenticated to: the link Amp's one rule gives `hop` (as the bind
   * used), when `channel_id` is open on that link. Empty otherwise (no such link, the channel is on another one, or the
   * link names no PeerId): then no seat is asked for that channel.
   */
  std::string ChannelRelayPeerId(const std::string& hop, const uint32_t channel_id) const {
    if (!runtime) {
      return {};
    }
    const auto link = runtime->ConnectedLinkFor(hop);
    if (!link || runtime->GetChannelState(*link, channel_id) != pp::amp::ChannelState::Open) {
      return {};
    }
    const auto snapshot = runtime->SnapshotOf(*link);
    return snapshot ? snapshot->peer_id : std::string();
  }

  /** `object` with `"seat_key"` added last, as JSON: the key's text is wiped here, the body is the caller's to wipe. */
  static std::vector<uint8_t> BodyWithSeatKey(const common::Object& object, const MediaRelaySeatKey& seat_key) {
    std::string json = common::DumpJson(object);
    std::string key_text = MediaRelaySeatKeyText(seat_key);
    json.pop_back(); // the object's closing brace
    // Room for all of it first: a buffer that grew would free a copy of the key's text unwiped.
    json.reserve(json.size() + key_text.size() + 16);
    json += R"(,"seat_key":")";
    json += key_text;
    json += R"("})";
    std::vector<uint8_t> body = JsonToBody(json);
    crypto::WipeWhole(key_text);
    crypto::WipeWhole(json);
    return body;
  }

  void PostIo(std::function<void()> task) {
    if (!runtime || !task) {
      return;
    }
    deferred.Post([rt = runtime](std::function<void()> t) { rt->PostToIo(std::move(t)); }, std::move(task));
  }

  Session* Find(const MediaRelaySessionId id) {
    auto it = sessions.find(id.value);
    return it == sessions.end() ? nullptr : it->second.get();
  }

  const Session* Find(const MediaRelaySessionId id) const {
    auto it = sessions.find(id.value);
    return it == sessions.end() ? nullptr : it->second.get();
  }

  void ScheduleWhenChannelOpen(const std::string& peer_key, const uint32_t channel_id, const Clock::time_point deadline,
                               std::function<void(bool open)> done) {
    if (!runtime || peer_key.empty()) {
      done(false);
      return;
    }
    AmpAwaitChannelOpen(
        *runtime, peer_key, channel_id, deadline,
        [done = std::move(done)](const pp::amp::ChannelOpenRoe& opened) { done(static_cast<bool>(opened)); });
  }

  /**
   * The hop has no link our channels could ride: neither a Connected one OpenChannel would take (direct, or nested
   * through a circuit) nor any other under its key. Its session is torn down.
   */
  bool PeerLinkMissing(const Session& session) const {
    if (!runtime || session.hop_peer_key.empty()) {
      return false;
    }
    const std::string& hop = session.hop_peer_key;
    return !runtime->ConnectedLinkFor(hop) && !runtime->SnapshotByDialKey(hop).handle.valid();
  }

  /** Io tick. At the runtime's cadence while it has sessions, an attach or notices; idle without. */
  std::chrono::milliseconds TickDeadlines() {
    DeliverClientNotices();
    const auto now = Clock::now();
    ExpireKeysSent(now);
    DeliverRekeyDones();
    FailAttachPastDeadline(now);
    RetryDataLaneIfDue(now);
    std::vector<MediaRelaySessionId> timed_out;
    std::vector<MediaRelaySessionId> link_lost;
    {
      std::lock_guard lock(mu);
      for (auto& [_, session] : sessions) {
        if (!session || session->phase == MediaRelayBundlePhase::Closing) {
          continue;
        }
        if (PeerLinkMissing(*session)) {
          link_lost.push_back(session->id);
          continue;
        }
        if (session->finished || session->deadline.time_since_epoch().count() == 0) {
          continue;
        }
        if (now >= session->deadline && session->phase != MediaRelayBundlePhase::Attached &&
            session->phase != MediaRelayBundlePhase::HostServe) {
          timed_out.push_back(session->id);
        }
      }
    }
    for (const auto id : link_lost) {
      std::lock_guard lock(mu);
      if (auto* session = Find(id)) {
        if (session->phase == MediaRelayBundlePhase::Closing) {
          continue;
        }
        TearDown(*session, false, Failure::Of(Err::Closed, "media-relay peer link lost"));
      }
    }
    for (const auto id : timed_out) {
      std::lock_guard lock(mu);
      if (auto* session = Find(id)) {
        TearDown(*session, false, Failure::Of(Err::Timeout, "media-relay timed out"));
      }
    }
    std::lock_guard lock(mu);
    const bool idle = sessions.empty() && pending_client_notices_.empty() && !client_.channel && rekey_dones_.empty() &&
                      rekey_asks_.empty() && !KeyAwaitedLocked();
    return idle ? pp::amp::AmpRuntime::kIoTickIdle : std::chrono::milliseconds(0);
  }

  /** Io tick: a `key` the relay did not answer in kMediaRelayRekeyWait is NotRecorded (the mesh sends it no more). */
  void ExpireKeysSent(const Clock::time_point now) {
    std::lock_guard lock(mu);
    for (auto& sent : client_.keys_sent) { // in send order, so in deadline order
      if (now < sent.deadline) {
        break;
      }
      if (sent.done) { // answered now; kept until the relay's own answer to it comes
        AnswerRekeyLocked(std::exchange(sent.done, nullptr), MediaRelayRekey::NotRecorded);
      }
    }
  }

  void FinishQuote(Session& session, MediaRelayRoe<MediaRelayQuote> result) {
    if (session.finished) {
      return;
    }
    session.finished = true;
    auto cb = std::move(session.on_quote);
    session.on_quote = nullptr;
    if (cb) {
      cb(std::move(result));
    }
  }

  void FinishAttach(Session& session, MediaRelayRoe<MediaRelayAttachResult> result) {
    if (session.finished) {
      return;
    }
    session.finished = true;
    auto cb = std::move(session.on_attach);
    session.on_attach = nullptr;
    if (cb) {
      cb(std::move(result));
    }
  }

  void TearDown(Session& session, const bool local_cancel, Failure failure) {
    session.local_cancel = local_cancel || session.local_cancel;
    session.phase = MediaRelayBundlePhase::Closing;
    if (session.channel) {
      CloseQuietSlot(session.channel);
    }
    if (!session.finished) {
      if (failure.message.empty()) {
        failure = Aborted();
      }
      if (session.role == MediaRelayBundleRole::ClientQuote) {
        FinishQuote(session, failure);
      } else if (session.role == MediaRelayBundleRole::ClientAttach) {
        FinishAttach(session, failure);
      } else {
        session.finished = true;
      }
    }
    sessions.erase(session.id.value);
  }

  /**
   * Requires `mu`. Drops the attached session (remote channel or local hop). Lock order: us → server. A channel
   * still set here is closed here, on the hop's link, under the io lock: a caller off the io thread holds
   * that lock first (io → mu), or takes the channels out and closes them after `mu` (Detach).
   */
  void DetachClientLocked() {
    if (client_.attach_done) {
      FinishPendingAttachLocked(Aborted());
    }
    if (client_.data_channel) {
      CloseQuietSlot(client_.data_channel);
    }
    if (client_.channel) {
      CloseQuietSlot(client_.channel);
    }
    AnswerKeysSentLocked();
    client_ = {};
    publishers_held_.clear(); // the session's end ends its publishers: the next attach's full set starts afresh
    if (local_server) {
      local_server->DetachLocal();
    }
  }

  /** This node's own hop tells us as a remote one would (guarded: a notice already posted may outlive this client). */
  std::function<void(const MediaRelayPublishers&)> LocalPublishersHandler() {
    return lifetime.Bind([this](const MediaRelayPublishers& publishers) { ApplyPublishers(publishers); });
  }

  /** The relay's `publishers` (remote or this node's own hop): what changed, told to the owner, not under `mu`. */
  void ApplyPublishers(const MediaRelayPublishers& publishers) {
    std::vector<MediaRelayPublisherEvent> events;
    std::function<void(uint32_t, bool)> on_publisher;
    {
      std::lock_guard lock(mu);
      events = ApplyMediaRelayPublishers(publishers_held_, publishers);
      on_publisher = on_publisher_;
    }
    if (on_publisher) {
      for (const auto& event : events) {
        on_publisher(event.stream_id, event.joined);
      }
    }
  }

  /** The hop's control to an attached client: its acks, a `repair` of our data frames (TC009), and `publishers`. */
  void HandleClientControl(const std::vector<uint8_t>& body) {
    auto root = common::TryParseObject(BodyToJson(body));
    if (!root) {
      return;
    }
    const std::string op = root->getString("op").value_or("");
    if (op == "publishers") {
      ApplyPublishers(MediaRelayPublishersFromJson(*root));
      return;
    }
    if (op == "key") { // the relay's answer to the oldest `key` still waiting (it answers a seat's messages in order)
      std::lock_guard lock(mu);
      if (!client_.keys_sent.empty()) { // a late answer to one already answered NotRecorded only leaves the queue
        AnswerRekeyLocked(std::move(client_.keys_sent.front().done), root->getIf<bool>("ok").value_or(false)
                                                                         ? MediaRelayRekey::Recorded
                                                                         : MediaRelayRekey::NotRecorded);
        client_.keys_sent.pop_front();
      }
      return;
    }
    if (op != "repair") {
      return;
    }
    std::function<void(uint16_t, std::vector<uint32_t>)> on_repair;
    {
      std::lock_guard lock(mu);
      on_repair = on_repair_;
    }
    if (on_repair) {
      on_repair(static_cast<uint16_t>(root->getNonNegInt("channel_id").value_or(0)), RepairSeqsFromJson(*root));
    }
  }

  bool HandleClientMediaFrame(const std::vector<uint8_t>& body) {
    if (body.empty()) {
      return true;
    }
    if (body[0] == '{') {
      HandleClientControl(body); // subscribe ack / control
      return true;
    }
    auto frame = DecodeMediaDataFrame(body);
    if (!frame) {
      return true;
    }
    FrameHandler on_frame;
    {
      std::lock_guard lock(mu);
      if (!client_.reader_started || !client_.on_frame) {
        return true;
      }
      const uint64_t key = MediaRelaySubKey(frame->stream_id, frame->channel_id);
      if (client_.subscriptions.find(key) == client_.subscriptions.end()) {
        return true;
      }
      on_frame = client_.on_frame;
    }
    if (on_frame) {
      on_frame(*frame);
    }
    return true;
  }

  void RebindClientMediaHandlers() {
    if (!client_.channel) {
      return;
    }
    client_.channel->SetFrameHandler([this](Roe<std::vector<uint8_t>> frame) {
      if (!frame) {
        HandleClientTransportLost();
        return false;
      }
      return HandleClientMediaFrame(*frame);
    });
    client_.channel->SetClosedCallback([this](const auto&) { HandleClientTransportLost(); });
  }

  void HandleClientTransportLost() {
    std::lock_guard lock(mu);
    if (!client_.channel) {
      return;
    }
    if (client_.attach_done) {
      // Lost before its lane opened: the attach fails, nothing was reported attached.
      FinishPendingAttachLocked(Failure::Of(Err::Closed, "media-relay channel closed before its data lane opened"));
      DetachClientLocked();
      return;
    }
    if (client_.data_channel) {
      CloseQuietSlot(client_.data_channel);
      client_.data_channel.reset();
    }
    CloseQuietSlot(client_.channel);
    client_.subscriptions.clear();
    client_.reader_started = false;
    AnswerKeysSentLocked(); // no answer comes on a channel that ended
    NotifyClientObserversLocked(MediaRelayClientLoss::TransportLost);
  }

  /**
   * Requires `mu`. Reports the attach waiting for its lane (`client_.attach_done`), once: ok when the lane opened,
   * else why not. Called under `mu`, as a bundle's own FinishAttach.
   */
  void FinishPendingAttachLocked(MediaRelayRoe<MediaRelayAttachResult> result) {
    AttachFinished done = std::move(client_.attach_done);
    client_.attach_done = nullptr;
    client_.attach_deadline = {};
    if (done) {
      done(std::move(result));
    }
  }

  /** Io tick: an attach whose lane did not open in its time fails (its control channel closes). */
  void FailAttachPastDeadline(const Clock::time_point now) {
    std::lock_guard lock(mu);
    if (!client_.attach_done || client_.attach_deadline == Clock::time_point{} || now < client_.attach_deadline) {
      return;
    }
    LaneLog().info << "media_relay data lane: not open in the attach's time: attach failed call_id="
                   << LogKey(client_.call_id);
    FinishPendingAttachLocked(Failure::Of(Err::Timeout, "media-relay: data lane did not open"));
    DetachClientLocked();
  }

  /**
   * Move channel to client_ then erase Session — never touch `session` after erase ([A027]). The attach is
   * reported once the data lane opens (`done`, FinishPendingAttachLocked).
   */
  void AdoptClientChannel(Session& session, AttachFinished done, MediaRelayAttachResult result) {
    auto channel = std::move(session.channel);
    const std::string hop = session.hop_peer_key;
    const std::string call_id = session.call_id;
    FrameHandler on_frame = std::move(session.on_frame);
    const uint64_t id = session.id.value;
    const auto deadline = session.deadline;
    const bool seat_bundle = session.seat_bundle;
    MediaRelaySeatFn seat_fn = std::move(session.seat);
    const int seat_version = session.seat_version;
    const MediaRelayName seat_name = session.seat_name.value_or(MediaRelayName{});
    const std::string relay_peer_id = session.relay_peer_id;
    sessions.erase(id);

    const bool replaced = static_cast<bool>(client_.channel);
    DetachClientLocked();
    if (replaced) {
      NotifyClientObserversLocked(MediaRelayClientLoss::Replaced);
    }
    // A client media session keeps its hop link hot (a relay's outer links are kept hot): one-way media
    // (a publisher only sends, a viewer only receives) gives one end no RX, and a cold link is
    // evicted after 5 s of silence. Hot keepalives carry an echo. Never cleared on detach — the
    // same node is often our circuit relay, whose reservation needs the hot tier too. Marked on the
    // io tick, without `mu` (the link strand calls into us holding its own lock).
    if (runtime) {
      pending_client_notices_.push_back([rt = runtime, hop]() { rt->MarkHot(hop); });
    }
    client_.channel = std::move(channel);
    client_.hop_peer_key = hop;
    client_.call_id = call_id;
    if (seat_bundle) {
      client_.seat = MediaRelaySeatHandle{next_seat.fetch_add(1, std::memory_order_relaxed)};
      client_.seat_fn = seat_version >= kMediaRelaySeatWireVersion ? std::move(seat_fn) : nullptr;
      client_.seat_version = seat_version;
      client_.seat_name = seat_name;
      client_.relay_peer_id = relay_peer_id;
      result.seat = client_.seat;
    }
    client_.on_frame = std::move(on_frame);
    client_.reader_started = false;
    client_.subscriptions.clear();
    client_.attach_done = std::move(done);
    client_.attach_result = std::move(result);
    client_.attach_deadline = deadline;
    RebindClientMediaHandlers();
    // Opened on the io tick, without `mu` (as MarkHot above).
    pending_client_notices_.push_back([this, hop, call_id]() { OpenDataLane(hop, call_id); });
  }

  /**
   * The data lane to `hop` for the attach to `call_id`: its media, best effort, on the same link as its control
   * channel (direct, or nested through a circuit). Not open yet, or ended: media is dropped and the lane tried
   * again. A hop that does not serve it is no media hop: the attach fails (or, attached, the session is lost).
   */
  void OpenDataLane(const std::string& hop, const std::string& call_id) {
    if (!runtime) {
      return;
    }
    const auto still_ours = [this, hop, call_id]() {
      return client_.channel && client_.hop_peer_key == hop && client_.call_id == call_id && !client_.data_channel;
    };
    {
      std::lock_guard lock(mu);
      if (!still_ours()) {
        LaneLog().info << "media_relay data lane: not opened (the attach moved on) call_id=" << LogKey(call_id);
        return;
      }
      client_.lane_opening = true;
      client_.lane_retry_at = {};
    }
    runtime->OpenChannel(hop, kMediaRelayDataProtocolId, pp::amp::MediaRelayDataChannelPolicy(),
                         [this, hop, still_ours](pp::amp::ChannelRoe opened) {
                           if (!opened) {
                             std::lock_guard lock(mu);
                             LaneFailedLocked(still_ours(), "open failed", opened.error().message,
                                              /*hop_serves_none=*/false);
                             return;
                           }
                           const uint32_t channel_id = *opened;
                           // The hop's answer: a hop that does not serve the lane says so (RefusedNoHandler);
                           // anything else — busy, a reset, no answer in time — may pass. One not open in time is
                           // reset by Amp, so the hop drops its end.
                           runtime->AwaitChannelOpen(
                               hop, channel_id, kDataLaneOpenTimeout,
                               [this, hop, channel_id, still_ours](const pp::amp::ChannelOpenRoe settled) {
                                 const auto outcome = settled ? pp::amp::ChannelOpenErr::Ok : settled.error().GetCode();
                                 OnLaneOpenSettled(hop, channel_id, outcome == pp::amp::ChannelOpenErr::Ok,
                                                   outcome == pp::amp::ChannelOpenErr::RefusedNoHandler, still_ours);
                               });
                         });
  }

  /** On the io thread: the lane open ended — open, refused (`refused`: the hop serves no lane), or not open in time. */
  template <typename StillOurs>
  void OnLaneOpenSettled(const std::string& hop, const uint32_t channel_id, const bool open, const bool refused,
                         const StillOurs& still_ours) {
    bool unused = false;
    {
      std::lock_guard lock(mu);
      const bool ours = still_ours();
      if (open && ours) {
        client_.lane_opening = false;
        client_.lane_failures = 0;
        BindDataLaneLocked(hop, channel_id);
        LaneLog().info << "media_relay data lane: open";
        if (client_.attach_done) {
          FinishPendingAttachLocked(client_.attach_result);
        }
      } else {
        // Open but no longer ours. One that did not open needs nothing here: refused or ended, it is gone already;
        // not open in time, AwaitChannelOpen reset it.
        unused = open;
        const char* what = open ? "attach moved on" : refused ? "refused (the hop serves no lane)" : "open timed out";
        LaneFailedLocked(ours, what, {}, refused);
      }
    }
    if (unused) {
      // Outside `mu`: the hop may have bound it, and a lane nobody reads loses that member's media. A fresh one
      // replaces it.
      ResetUnusedLane(hop, channel_id);
    }
  }

  /** How long a lane open may take before it is tried again. */
  static constexpr std::chrono::seconds kDataLaneOpenTimeout{5};

  /** Retry backoff after the n-th failure in a row: 1, 2, 4, 8, then 10 s. */
  static std::chrono::milliseconds DataLaneRetryDelay(const int failures) {
    const int shift = std::clamp(failures - 1, 0, 3);
    return std::min(std::chrono::milliseconds(1000 << shift), std::chrono::milliseconds(10000));
  }

  /**
   * Requires `mu`. A lane open failed. A hop that serves none (`hop_serves_none`) is no media hop: an attach waiting
   * for its lane fails, an attached session is lost (its observers re-attach elsewhere). Otherwise the io tick tries
   * again after a backoff, media dropped meanwhile. Closing the control channel here reaches the hop's link: the
   * callers run on the io thread (io → mu).
   */
  void LaneFailedLocked(const bool still_ours, const char* what, const std::string& detail,
                        const bool hop_serves_none) {
    if (!still_ours) {
      LaneLog().info << "media_relay data lane: " << what;
      return;
    }
    client_.lane_opening = false;
    if (hop_serves_none) {
      LaneLog().info << "media_relay data lane: " << what << ": not a media hop call_id=" << LogKey(client_.call_id);
      if (client_.attach_done) {
        FinishPendingAttachLocked(Failure::Of(Err::HopRefused, "media-relay: the hop serves no data lane"));
      } else {
        NotifyClientObserversLocked(MediaRelayClientLoss::TransportLost);
      }
      DetachClientLocked();
      return;
    }
    ++client_.lane_failures;
    const auto delay = DataLaneRetryDelay(client_.lane_failures);
    client_.lane_retry_at = Clock::now() + delay;
    LaneLog().info << "media_relay data lane: " << what << (detail.empty() ? "" : " (" + detail + ")")
                   << ": media dropped until it opens, again in " << delay.count() << " ms (failure "
                   << client_.lane_failures << ")";
  }

  /** On the io thread: reset a lane channel nobody will read, so the hop drops its end (bound only to be reset). */
  void ResetUnusedLane(const std::string& hop, const uint32_t channel_id) {
    if (auto lane = runtime->BindChannel(hop, channel_id, pp::amp::MediaRelayDataChannelPolicy(), {})) {
      lane->Reset();
    }
  }

  /** Io tick, without `mu`: a lane retry that is due. */
  void RetryDataLaneIfDue(const Clock::time_point now) {
    std::string hop;
    std::string call_id;
    {
      std::lock_guard lock(mu);
      if (!client_.channel || client_.data_channel || client_.lane_opening ||
          client_.lane_retry_at == Clock::time_point{} || now < client_.lane_retry_at) {
        return;
      }
      client_.lane_retry_at = {};
      hop = client_.hop_peer_key;
      call_id = client_.call_id;
    }
    OpenDataLane(hop, call_id);
  }

  /** Requires `mu`. */
  void BindDataLaneLocked(const std::string& hop, const uint32_t channel_id) {
    client_.data_channel = runtime->BindChannel(
        hop, channel_id, pp::amp::MediaRelayDataChannelPolicy(),
        [this](Roe<std::vector<uint8_t>> frame) {
          if (!frame) {
            return false;
          }
          return HandleClientMediaFrame(*frame);
        },
        // Posted, and bound to `lifetime` (as BindClientChannel's): the lane
        // can end under `mu`, or after we are gone.
        lifetime.Bind([this](const auto&) {
          PostIo([this] {
            std::lock_guard lock(mu);
            if (client_.data_channel && client_.data_channel->IsClosed()) {
              client_.data_channel.reset();
              LaneFailedLocked(static_cast<bool>(client_.channel), "lane ended", {}, /*hop_serves_none=*/false);
            }
          });
        }));
  }

  /** Requires `mu`. Attached to a remote hop: its attach reported (its lane opened once). */
  bool RemoteAttachedLocked() const { return client_.channel != nullptr && !client_.attach_done; }

  /**
   * Requires `mu`. Quote reply, or accept → attach replies, on a bundle's channel. `ask_seat`: set when a keyed attach's
   * accept was answered: the caller asks the seat function and sends the attach (SendSeatAttach), with `mu` released
   * for the call.
   */
  bool HandleSessionFrame(const MediaRelaySessionId id, Roe<std::vector<uint8_t>> frame, bool& ask_seat) {
    auto* session = Find(id);
    if (!session) {
      return false;
    }
    if (!frame) {
      TearDown(*session, false, Failure::Of(Err::Closed, "media-relay channel failed"));
      return false;
    }
    auto root = common::TryParseObject(BodyToJson(*frame));
    if (!root) {
      TearDown(*session, false, Failure::Of(Err::BadReply, "invalid media-relay json"));
      return false;
    }
    if (PeerLoadBook* book = loads.load(std::memory_order_acquire)) {
      NoteReplyLoads(*book, session->hop_peer_key, MeshService::MediaRelay, *root, PeerLoadBook::NowMs());
    }
    if (session->role == MediaRelayBundleRole::ClientQuote && session->phase == MediaRelayBundlePhase::WaitQuote) {
      const auto decision =
          DecideMediaRelayQuoteAck({.phase = session->phase, .ack_ok = root->getIf<bool>("ok").value_or(false)});
      if (decision == MediaRelayQuoteAckDecision::IgnoreStale) {
        return true;
      }
      if (decision == MediaRelayQuoteAckDecision::Fail) {
        if (session->seat_version >= kMediaRelaySeatWireVersion && session->request &&
            session->request->v1_session_id && root->getString("code").value_or("") == "bad_version" &&
            !ServesSeats(*root)) {
          FallBackToOlderQuote(*session); // a relay serving only v1, and the caller allowed one
          return false;
        }
        TearDown(*session, false, Refusal(*root, "quote failed"));
        return false;
      }
      auto quote = ParseQuoteResponse(*root);
      if (session->seat_bundle) {
        quote.seat_version = session->seat_version;
        if (session->seat_version >= kMediaRelaySeatWireVersion) {
          quote.seat_name = session->seat_name;
        }
      }
      session->phase = MediaRelayBundlePhase::Closing;
      FinishQuote(*session, std::move(quote));
      // A quote channel is one-shot: the attach opens its own.
      if (session->channel) {
        CloseQuietSlot(session->channel);
      }
      sessions.erase(id.value);
      return false;
    }
    if (session->role != MediaRelayBundleRole::ClientAttach) {
      return true;
    }
    if (session->phase == MediaRelayBundlePhase::WaitAccept) {
      if (!root->getIf<bool>("ok").value_or(false)) {
        TearDown(*session, false, Refusal(*root, "accept failed"));
        return false;
      }
      session->session_token = root->getString("session_token").value_or("");
      session->phase = MediaRelayBundlePhase::OutboundAttach;
      if (session->seat_version >= kMediaRelaySeatWireVersion) {
        ask_seat = true; // its key is asked for with `mu` released: SendSeatAttach
        return true;
      }
      common::Object attach_req;
      attach_req.set("v", int64_t{kMediaRelayWireVersion});
      attach_req.set("op", "attach");
      attach_req.set("session_token", session->session_token);
      attach_req.set("call_id", session->call_id);
      attach_req.set("auth", session->auth_stub);
      if (!session->channel->Send(JsonToBody(common::DumpJson(attach_req)))) {
        TearDown(*session, false, Failure::Of(Err::ChannelFailed, "failed to send attach"));
        return false;
      }
      session->phase = MediaRelayBundlePhase::WaitAttachAck;
      return true;
    }
    if (session->phase == MediaRelayBundlePhase::WaitAttachAck) {
      const auto decision =
          DecideMediaRelayAttachAck({.phase = session->phase, .ack_ok = root->getIf<bool>("ok").value_or(false)});
      if (decision == MediaRelayAttachAckDecision::IgnoreStale) {
        return true;
      }
      if (decision == MediaRelayAttachAckDecision::Fail) {
        TearDown(*session, false, Refusal(*root, "attach failed"));
        return false;
      }
      if (session->cut) { // Detach or Stop came meanwhile: the seat is not taken
        TearDown(*session, true, Aborted());
        return false;
      }
      session->phase = MediaRelayBundlePhase::Attached;
      MediaRelayAttachResult out;
      out.ok = true;
      out.session_token = session->session_token;
      // Reported once the data lane opens: the session is no media path before it.
      AttachFinished done = std::move(session->on_attach);
      session->on_attach = nullptr;
      session->finished = true;
      AdoptClientChannel(*session, std::move(done), std::move(out));
      return true;
    }
    return true;
  }

  void BindClientChannel(Session& session, const std::string& peer_key, const uint32_t channel_id) {
    const MediaRelaySessionId id = session.id;
    session.channel = runtime->BindChannel(
        peer_key, channel_id, pp::amp::MediaRelayClientChannelPolicy(),
        [this, id](Roe<std::vector<uint8_t>> frame) {
          std::unique_lock lock(mu);
          bool ask_seat = false;
          const bool keep = HandleSessionFrame(id, std::move(frame), ask_seat);
          if (ask_seat) {
            SendSeatAttach(lock, id);
          }
          return keep;
        },
        // Posted: a write that fails closes the channel inside Send, and several sends
        // run under `mu` (HandleSessionFrame, OpenAndSend) — handling it inline re-locked `mu`.
        // Bound to `lifetime`: the callback can fire after this coordinator is freed (MeshHost
        // frees L4 before Amp tears down its channels).
        lifetime.Bind([this, id](const auto&) {
          PostIo([this, id] {
            std::lock_guard lock(mu);
            if (auto* session = Find(id)) {
              const auto decision = DecideMediaRelayBundleClose({
                  .phase = session->phase,
                  .local_cancel = session->local_cancel,
                  .remote_terminal = true,
                  .finished = session->finished,
              });
              if (decision != MediaRelayBundleCloseDecision::Ignore) {
                TearDown(*session, session->local_cancel,
                         session->local_cancel ? Aborted() : Failure::Of(Err::Closed, "media-relay channel closed"));
              }
            }
          });
        }));
  }

  /**
   * Open a direct channel to the hop, then send `json` and wait in `wait_phase`. A keyed quote (`json` empty) is made
   * once the channel opened, from the name the seat function gives for the relay the link authenticated
   * (SeatQuoteJson).
   */
  void OpenAndSend(Session& session, const std::string& json, const MediaRelayBundlePhase wait_phase,
                   const char* send_error) {
    const MediaRelaySessionId id = session.id;
    const std::string hop = session.hop_peer_key;
    const auto deadline = session.deadline;
    runtime->OpenChannel(
        hop, kMediaRelayProtocolId, pp::amp::MediaRelayClientChannelPolicy(),
        [this, id, hop, deadline, json, wait_phase, send_error](pp::amp::ChannelRoe channel) {
          uint32_t channel_id = 0;
          {
            std::lock_guard lock(mu);
            auto* session = Find(id);
            if (!session) {
              return;
            }
            if (!channel) {
              TearDown(*session, false, WrapLinkFailure(channel.error()));
              return;
            }
            channel_id = *channel;
          }
          ScheduleWhenChannelOpen(
              hop, channel_id, deadline, [this, id, hop, channel_id, json, wait_phase, send_error](const bool open) {
                std::unique_lock lock(mu);
                auto* session = Find(id);
                if (!session) {
                  return;
                }
                if (!open) {
                  TearDown(*session, false, Failure::Of(Err::ChannelFailed, "media-relay: channel open failed"));
                  return;
                }
                BindClientChannel(*session, hop, channel_id);
                session->relay_peer_id = ChannelRelayPeerId(hop, channel_id);
                session->phase = wait_phase;
                std::string body = json;
                if (body.empty()) {
                  auto made = SeatQuoteJson(lock, id);
                  if (!made) {
                    return; // torn down
                  }
                  body = std::move(*made);
                  session = Find(id);
                }
                if (!session->channel || !session->channel->Send(JsonToBody(body))) {
                  TearDown(*session, false, Failure::Of(Err::ChannelFailed, send_error));
                }
              });
        });
  }

  /** A keyed quote (`session.seat_version` 2) is made once its channel opened: OpenAndSend with no JSON. */
  void BeginQuote(Session& session, const MediaRelayQuoteRequest& request) {
    session.phase = MediaRelayBundlePhase::OutboundQuote;
    const bool keyed = session.seat_version >= kMediaRelaySeatWireVersion;
    OpenAndSend(session, keyed ? std::string() : QuoteJson(request, std::nullopt), MediaRelayBundlePhase::WaitQuote,
                "failed to send quote");
  }

  /**
   * `lock` holds `mu`. A keyed quote's JSON: the seat function's name for the relay (asked with `mu` released). None
   * when the session went meanwhile, or is torn down here: cut (Aborted), no relay PeerId, or no answer (NoSeatAnswer).
   */
  std::optional<std::string> SeatQuoteJson(std::unique_lock<std::mutex>& lock, const MediaRelaySessionId id) {
    auto* session = Find(id);
    if (!session || session->finished) {
      return std::nullopt;
    }
    if (session->cut || !session->seat || !session->request) {
      TearDown(*session, true, Aborted());
      return std::nullopt;
    }
    const std::string relay = session->relay_peer_id; // the PeerId of the link carrying this channel
    if (relay.empty()) {
      TearDown(*session, false, Failure::Of(Err::LinkFailed, "media-relay: the channel's link names no relay"));
      return std::nullopt;
    }
    const auto answer = CallSeat(lock, session->seat, relay, MediaRelaySeatAsk::Name);
    session = Find(id);
    if (!session || session->finished) {
      return std::nullopt;
    }
    if (session->cut) {
      TearDown(*session, true, Aborted());
      return std::nullopt;
    }
    if (!answer) {
      TearDown(*session, false, Failure::Of(Err::NoSeatAnswer, "media-relay: no seat answer for this relay"));
      return std::nullopt;
    }
    session->seat_name = answer->name;
    return QuoteJson(*session->request, answer->name);
  }

  /**
   * Requires `mu`. A keyed quote refused `bad_version` by a relay serving only v1, the caller having allowed it
   * (`v1_session_id`): quoted again there as an older seat, on a channel of its own; the quote says `seat_version` 1.
   */
  void FallBackToOlderQuote(Session& session) {
    session.seat_version = kMediaRelayWireVersion;
    session.seat = nullptr; // an older seat is never asked a name or a key
    session.call_id = *session.request->v1_session_id;
    session.phase = MediaRelayBundlePhase::OutboundQuote;
    if (session.channel) {
      CloseQuietSlot(session.channel); // quiet: its close is not this session's end
    }
    const MediaRelaySessionId id = session.id;
    PostIo([this, id] {
      Session* raw = nullptr;
      MediaRelayQuoteRequest request;
      {
        std::lock_guard lock(mu);
        raw = Find(id);
        if (!raw || raw->finished || !raw->request) {
          return;
        }
        request = *raw->request;
        request.session_id = raw->call_id;
      }
      BeginQuote(*raw, request);
    });
  }

  /**
   * `lock` holds `mu`. A keyed attach whose accept was answered: the seat function's name and key for the relay (asked
   * with `mu` released), then the attach. Torn down when cut (Aborted), with no relay PeerId, or no fitting answer (no
   * key, or not the quote's name: NoSeatAnswer). The key's text and body are wiped once sent.
   */
  void SendSeatAttach(std::unique_lock<std::mutex>& lock, const MediaRelaySessionId id) {
    auto* session = Find(id);
    if (!session || session->finished) {
      return;
    }
    if (session->cut || !session->seat) {
      TearDown(*session, true, Aborted());
      return;
    }
    const std::string relay = session->relay_peer_id; // the PeerId of the link carrying this channel
    if (relay.empty()) {
      TearDown(*session, false, Failure::Of(Err::LinkFailed, "media-relay: the channel's link names no relay"));
      return;
    }
    const auto answer = CallSeat(lock, session->seat, relay, MediaRelaySeatAsk::NameAndKey);
    session = Find(id);
    if (!session || session->finished) {
      return;
    }
    if (session->cut) {
      TearDown(*session, true, Aborted());
      return;
    }
    if (!answer || !answer->seat_key || !session->seat_name || answer->name != *session->seat_name) {
      TearDown(*session, false, Failure::Of(Err::NoSeatAnswer, "media-relay: no seat answer for this relay"));
      return;
    }
    common::Object attach_req;
    attach_req.set("v", int64_t{kMediaRelaySeatWireVersion});
    attach_req.set("op", "attach");
    attach_req.set("session_token", session->session_token);
    attach_req.set("name", MediaRelayNameText(answer->name));
    std::vector<uint8_t> body = BodyWithSeatKey(attach_req, *answer->seat_key);
    const bool sent = session->channel && session->channel->Send(std::span<const uint8_t>(body));
    crypto::WipeWhole(body);
    if (!sent) {
      TearDown(*session, false, Failure::Of(Err::ChannelFailed, "failed to send attach"));
      return;
    }
    session->phase = MediaRelayBundlePhase::WaitAttachAck;
  }

  void BeginAttach(Session& session) {
    session.phase = MediaRelayBundlePhase::OutboundAccept;
    common::Object accept_req;
    accept_req.set("v", int64_t{session.seat_version >= kMediaRelaySeatWireVersion ? kMediaRelaySeatWireVersion
                                                                                   : kMediaRelayWireVersion});
    accept_req.set("op", "accept");
    accept_req.set("quote_id", session.quote_id);
    const std::string json = common::DumpJson(accept_req);
    OpenAndSend(session, json, MediaRelayBundlePhase::WaitAccept, "failed to send accept");
  }

  /** Io lane: run the rekeys asked, in call order (Rekey). */
  void RunRekeys() {
    std::unique_lock lock(mu);
    while (!rekey_asks_.empty()) {
      RekeyAsk ask = std::move(rekey_asks_.front());
      rekey_asks_.pop_front();
      RekeyLocked(lock, std::move(ask));
    }
  }

  /**
   * `lock` holds `mu`; io lane. One Rekey: the seat function's key for the seat's relay (asked with `mu` released), sent
   * as the seat's `key` (remote: answered by the relay, or NotRecorded after kMediaRelayRekeyWait) or given to this
   * node's own relay (local: answered at once). MEDIA_RELAY_SEATS.md § Rekey.
   */
  void RekeyLocked(std::unique_lock<std::mutex>& lock, RekeyAsk ask) {
    if (!started.load(std::memory_order_acquire)) {
      AnswerRekeyLocked(std::move(ask.done), MediaRelayRekey::NotAttached);
      return;
    }
    const auto current = [this, &ask] {
      return ask.seat && client_.seat == ask.seat && (client_.local_seat || client_.channel);
    };
    if (!current()) {
      AnswerRekeyLocked(std::move(ask.done), MediaRelayRekey::NoSeat);
      return;
    }
    if (client_.seat_version < kMediaRelaySeatWireVersion) { // an older seat holds no key, and keeps its seat
      AnswerRekeyLocked(std::move(ask.done), MediaRelayRekey::NotRecorded);
      return;
    }
    const std::string relay = client_.local_seat ? runtime->LocalPeerId() : client_.relay_peer_id;
    const auto answer = CallSeat(lock, client_.seat_fn, relay, MediaRelaySeatAsk::NameAndKey);
    if (!current()) {
      AnswerRekeyLocked(std::move(ask.done), MediaRelayRekey::NoSeat);
      return;
    }
    if (!answer || !answer->seat_key || answer->name != client_.seat_name) {
      AnswerRekeyLocked(std::move(ask.done), MediaRelayRekey::NoAnswer);
      return;
    }
    if (client_.local_seat) {
      const auto moved = local_server ? local_server->RekeyLocal(answer->name, *answer->seat_key) : std::nullopt;
      AnswerRekeyLocked(std::move(ask.done), moved ? MediaRelayRekey::Recorded : MediaRelayRekey::NoSeat);
      return;
    }
    if (client_.keys_sent.size() >= kMaxKeysAwaitingRelay) { // the relay answers none: send no more
      AnswerRekeyLocked(std::move(ask.done), MediaRelayRekey::NotRecorded);
      return;
    }
    common::Object key_req;
    key_req.set("v", int64_t{kMediaRelaySeatWireVersion});
    key_req.set("op", "key");
    std::vector<uint8_t> body = BodyWithSeatKey(key_req, *answer->seat_key);
    const bool sent = static_cast<bool>(client_.channel->Send(std::span<const uint8_t>(body)));
    crypto::WipeWhole(body);
    if (!sent) {
      AnswerRekeyLocked(std::move(ask.done), MediaRelayRekey::NotRecorded);
      return;
    }
    client_.keys_sent.push_back({std::move(ask.done), Clock::now() + rekey_wait});
  }

  /** Posts `on_finished` its failure to io and returns true when a bundle cannot start. */
  template <typename Finished>
  bool RefuseStart(const std::string& hop_peer_key, Finished& on_finished) {
    std::optional<Failure> why;
    if (!started.load(std::memory_order_acquire)) {
      why = Failure::Of(Err::NotStarted, "media-relay service not started");
    } else if (const auto link = runtime->GetLinkSnapshot(hop_peer_key);
               !link.has_endpoint && link.phase != pp::amp::PeerLinkPhase::Connected) {
      // Neither an address nor a link (a hop behind a circuit is reached by a link nested through it).
      why = Failure::Of(Err::HopNoEndpoint, "hop peer endpoint not registered");
    }
    if (!why) {
      return false;
    }
    if (on_finished) {
      runtime->PostToIo([on_finished = std::move(on_finished), why = *why]() mutable { on_finished(why); });
    }
    return true;
  }
};

MediaRelayClientCoordinator::MediaRelayClientCoordinator(pp::amp::AmpRuntime& runtime, MediaRelayServer* local_server)
    : impl_(std::make_unique<Impl>()), runtime_(runtime) {
  impl_->runtime = &runtime_;
  impl_->local_server = local_server;
}

MediaRelayClientCoordinator::~MediaRelayClientCoordinator() {
  Stop();
}

void MediaRelayClientCoordinator::Start() {
  if (impl_->started.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  auto tick =
      impl_->lifetime.Bind([impl = impl_.get()](std::chrono::milliseconds* due) { *due = impl->TickDeadlines(); });
  impl_->io_tick_id = runtime_.AddIoDueTick([tick = std::move(tick)] {
    auto due = pp::amp::AmpRuntime::kIoTickIdle; // stopped: nothing due
    tick(&due);
    return due;
  });
}

void MediaRelayClientCoordinator::Stop() {
  // Idempotent: the destructor Stops again, possibly after MeshHost::Stop freed the runtime.
  if (!impl_->started.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  runtime_.RemoveIoTick(impl_->io_tick_id);
  impl_->io_tick_id = 0;
  AbortInflight();
  impl_->lifetime.Invalidate();
}

bool MediaRelayClientCoordinator::IsStarted() const {
  return impl_->started.load(std::memory_order_acquire);
}

void MediaRelayClientCoordinator::SetPeerLoadBook(PeerLoadBook* book) {
  impl_->loads.store(book, std::memory_order_release);
}

void MediaRelayClientCoordinator::AbortInflight() {
  pp::amp::IoLaneMutex::SetupScope teardown; // Leave / shutdown: may wait off the lane (#816)
  // Sync under lock — never PostIo(raw Impl*) that can outlive Stop/TearDown.
  std::vector<QuoteFinished> quote_cbs;
  std::vector<AttachFinished> attach_cbs;
  // Strand before mu (IO callbacks hold the strand); see CircuitClientCoordinator::AbortInflight.
  std::vector<std::function<void()>> rekey_dones;
  runtime_.WithIoLock([&]() {
    std::lock_guard lock(impl_->mu);
    impl_->CutSeatsLocked();
    impl_->DetachClientLocked();
    for (auto& ask : impl_->rekey_asks_) { // asked, not yet run: the client is going
      impl_->AnswerRekeyLocked(std::move(ask.done), MediaRelayRekey::NotAttached);
    }
    impl_->rekey_asks_.clear();
    rekey_dones.swap(impl_->rekey_dones_);
    std::vector<uint64_t> ids;
    ids.reserve(impl_->sessions.size());
    for (auto& [id, _] : impl_->sessions) {
      ids.push_back(id);
    }
    for (const auto id : ids) {
      auto* session = impl_->Find(MediaRelaySessionId{id});
      if (!session) {
        continue;
      }
      session->local_cancel = true;
      session->phase = MediaRelayBundlePhase::Closing;
      if (session->channel) {
        CloseQuietSlot(session->channel);
      }
      if (!session->finished) {
        session->finished = true;
        if (session->role == MediaRelayBundleRole::ClientQuote && session->on_quote) {
          quote_cbs.push_back(std::move(session->on_quote));
        } else if (session->role == MediaRelayBundleRole::ClientAttach && session->on_attach) {
          attach_cbs.push_back(std::move(session->on_attach));
        }
      }
      impl_->sessions.erase(id);
    }
  });
  {
    std::unique_lock lock(impl_->mu);
    impl_->WaitSeatCalls(lock); // a seat function call on another thread (AttachAsLocalSeat) returns first
  }
  for (auto& done : rekey_dones) { // the io tick is gone: answered here
    done();
  }
  for (auto& cb : quote_cbs) {
    cb(Aborted());
  }
  for (auto& cb : attach_cbs) {
    cb(Aborted());
  }
  // Poison already-queued PostIo(self) work; new posts after this capture a fresh snap.
  impl_->deferred.Invalidate();
}

MediaRelaySessionId MediaRelayClientCoordinator::StartQuote(const std::string& hop_peer_key,
                                                            const MediaRelayQuoteRequest& request,
                                                            QuoteFinished on_finished, const int timeout_ms) {
  if (impl_->RefuseStart(hop_peer_key, on_finished)) {
    return {};
  }
  const MediaRelaySessionId id{impl_->next_id.fetch_add(1, std::memory_order_relaxed)};
  impl_->PostIo(
      [impl = impl_.get(), id, hop_peer_key, request, on_finished = std::move(on_finished), timeout_ms]() mutable {
        Impl::Session* raw = nullptr;
        {
          std::lock_guard lock(impl->mu);
          auto session = std::make_unique<Impl::Session>();
          session->id = id;
          session->role = MediaRelayBundleRole::ClientQuote;
          session->hop_peer_key = hop_peer_key;
          session->call_id = request.session_id;
          if (request.seat) { // keyed: the relay is told the name the seat function gives, never the session id
            session->seat_bundle = true;
            session->seat_version = kMediaRelaySeatWireVersion;
            session->seat = request.seat;
            session->request = request;
            session->call_id.clear();
          }
          session->on_quote = std::move(on_finished);
          session->deadline = Clock::now() + std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 8000);
          raw = session.get();
          impl->sessions[id.value] = std::move(session);
        }
        impl->BeginQuote(*raw, request);
      });
  return id;
}

MediaRelaySessionId MediaRelayClientCoordinator::StartAttach(const std::string& hop_peer_key,
                                                             const std::string& quote_id, const std::string& call_id,
                                                             const std::string& auth_stub, FrameHandler on_frame,
                                                             AttachFinished on_finished, const int timeout_ms) {
  if (impl_->started.load(std::memory_order_acquire) && (quote_id.empty() || call_id.empty())) {
    if (on_finished) {
      runtime_.PostToIo([on_finished = std::move(on_finished)]() mutable {
        on_finished(Failure::Of(Err::BadRequest, "missing quote_id or call_id"));
      });
    }
    return {};
  }
  if (impl_->RefuseStart(hop_peer_key, on_finished)) {
    return {};
  }
  const MediaRelaySessionId id{impl_->next_id.fetch_add(1, std::memory_order_relaxed)};
  impl_->PostIo([impl = impl_.get(), id, hop_peer_key, quote_id, call_id, auth_stub, on_frame = std::move(on_frame),
                 on_finished = std::move(on_finished), timeout_ms]() mutable {
    Impl::Session* raw = nullptr;
    {
      std::lock_guard lock(impl->mu);
      auto session = std::make_unique<Impl::Session>();
      session->id = id;
      session->role = MediaRelayBundleRole::ClientAttach;
      session->hop_peer_key = hop_peer_key;
      session->quote_id = quote_id;
      session->call_id = call_id;
      session->auth_stub = auth_stub;
      session->on_frame = std::move(on_frame);
      session->on_attach = std::move(on_finished);
      session->deadline = Clock::now() + std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 8000);
      raw = session.get();
      impl->sessions[id.value] = std::move(session);
    }
    impl->BeginAttach(*raw);
  });
  return id;
}

MediaRelaySessionId MediaRelayClientCoordinator::StartSeatAttach(const std::string& hop_peer_key,
                                                                 const MediaRelayQuote& quote, MediaRelaySeatFn seat,
                                                                 std::optional<std::string> v1_session_id,
                                                                 FrameHandler on_frame, AttachFinished on_finished,
                                                                 const int timeout_ms) {
  const bool keyed = quote.seat_version >= kMediaRelaySeatWireVersion;
  const bool usable = !quote.quote_id.empty() && (keyed ? quote.seat_name.has_value() && static_cast<bool>(seat)
                                                        : v1_session_id.has_value() && !v1_session_id->empty());
  if (impl_->started.load(std::memory_order_acquire) && !usable) {
    if (on_finished) {
      runtime_.PostToIo([on_finished = std::move(on_finished), keyed]() mutable {
        on_finished(Failure::Of(Err::BadRequest, keyed ? "missing quote_id, the quote's name or a seat function"
                                                       : "missing quote_id or v1_session_id"));
      });
    }
    return {};
  }
  if (impl_->RefuseStart(hop_peer_key, on_finished)) {
    return {};
  }
  const MediaRelaySessionId id{impl_->next_id.fetch_add(1, std::memory_order_relaxed)};
  impl_->PostIo([impl = impl_.get(), id, hop_peer_key, quote, keyed, seat = std::move(seat),
                 v1_session_id = std::move(v1_session_id), on_frame = std::move(on_frame),
                 on_finished = std::move(on_finished), timeout_ms]() mutable {
    Impl::Session* raw = nullptr;
    {
      std::lock_guard lock(impl->mu);
      auto session = std::make_unique<Impl::Session>();
      session->id = id;
      session->role = MediaRelayBundleRole::ClientAttach;
      session->hop_peer_key = hop_peer_key;
      session->quote_id = quote.quote_id;
      session->seat_bundle = true;
      if (keyed) {
        session->seat_version = kMediaRelaySeatWireVersion;
        session->seat = std::move(seat);
        session->seat_name = quote.seat_name;
        session->call_id = MediaRelayNameText(*quote.seat_name); // this client's own key for the attach, never sent
      } else { // the quote fell back to v1: an older seat, under the id the caller allowed
        session->seat_version = kMediaRelayWireVersion;
        session->call_id = *v1_session_id;
        session->auth_stub = *v1_session_id;
      }
      session->on_frame = std::move(on_frame);
      session->on_attach = std::move(on_finished);
      session->deadline = Clock::now() + std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 8000);
      raw = session.get();
      impl->sessions[id.value] = std::move(session);
    }
    impl->BeginAttach(*raw);
  });
  return id;
}

void MediaRelayClientCoordinator::Rekey(const MediaRelaySeatHandle seat, std::function<void(MediaRelayRekey)> done) {
  if (!IsStarted()) {
    if (done) {
      runtime_.PostToIo([done = std::move(done)] { done(MediaRelayRekey::NotAttached); });
    }
    return;
  }
  {
    std::lock_guard lock(impl_->mu);
    impl_->rekey_asks_.push_back({seat, std::move(done)});
  }
  impl_->PostIo([impl = impl_.get()] { impl->RunRekeys(); });
}

void MediaRelayClientCoordinator::SetRekeyWaitForTest(const std::chrono::milliseconds wait) {
  std::lock_guard lock(impl_->mu);
  impl_->rekey_wait = wait;
}

std::function<void()> MediaRelayClientCoordinator::CancelLater(const MediaRelaySessionId id) {
  return impl_->lifetime.Bind([this, id] { Cancel(id); });
}

void MediaRelayClientCoordinator::Cancel(const MediaRelaySessionId id) {
  if (!id) {
    return;
  }
  impl_->PostIo([impl = impl_.get(), id] {
    std::lock_guard lock(impl->mu);
    if (auto* session = impl->Find(id)) {
      impl->TearDown(*session, true, Aborted());
    }
  });
}

MediaRelayBundlePhase MediaRelayClientCoordinator::Phase(const MediaRelaySessionId id) const {
  std::lock_guard lock(impl_->mu);
  if (const auto* session = impl_->Find(id)) {
    return session->phase;
  }
  return MediaRelayBundlePhase::Idle;
}

bool MediaRelayClientCoordinator::IsSessionActive(const MediaRelaySessionId id) const {
  return MediaRelayBundlePhaseIsActive(Phase(id));
}

void MediaRelayClientCoordinator::StartClientFrameReader() {
  std::lock_guard lock(impl_->mu);
  impl_->client_.reader_started = true;
}

uint64_t MediaRelayClientCoordinator::AddClientTransportLostObserver(
    std::function<void(MediaRelayClientLoss)> observer) {
  std::lock_guard lock(impl_->mu);
  const uint64_t token = impl_->next_observer_token_++;
  impl_->client_lost_observers_.emplace(token, std::move(observer));
  return token;
}

void MediaRelayClientCoordinator::RemoveClientTransportLostObserver(uint64_t token) {
  std::lock_guard lock(impl_->mu);
  impl_->client_lost_observers_.erase(token);
}

MediaRelayRoe<MediaRelayAttachResult> MediaRelayClientCoordinator::AttachAsLocalHop(
    const std::string& call_id, std::function<void(MediaDataFrame)> on_frame) {
  if (call_id.empty()) {
    return Failure::Of(Err::BadRequest, "missing call_id");
  }
  if (!IsStarted() || !impl_->local_server || !impl_->local_server->IsStarted()) {
    return Failure::Of(Err::NotStarted, "media_relay not started");
  }
  const std::string local_peer = runtime_.LocalPeerId();
  if (local_peer.empty()) {
    return Failure::Of(Err::NotStarted, "amp media-relay: missing local peer id");
  }
  // io → mu, as the io tick: replacing a remote attach closes its channels, on the link, under the io lock.
  return runtime_.WithIoLock([&]() -> MediaRelayRoe<MediaRelayAttachResult> {
    std::lock_guard lock(impl_->mu);
    if (!impl_->local_server->LocalAttachedTo(call_id, local_peer)) {
      impl_->DetachClientLocked();
    }
    auto attached = impl_->local_server->AttachLocal(call_id, local_peer, std::move(on_frame));
    if (attached) {
      impl_->local_server->SetLocalRepairHandler(impl_->on_repair_);
      if (impl_->on_publisher_) {
        impl_->local_server->SetLocalPublishersHandler(impl_->LocalPublishersHandler());
      }
      impl_->client_.seat = {}; // an older seat: no handle
      impl_->client_.seat_fn = nullptr;
      impl_->client_.local_seat = false;
    }
    return attached;
  });
}

MediaRelayRoe<MediaRelayAttachResult> MediaRelayClientCoordinator::AttachAsLocalSeat(MediaRelaySeatFn seat,
                                                                                     FrameHandler on_frame) {
  if (!seat) {
    return Failure::Of(Err::BadRequest, "missing seat function");
  }
  if (!IsStarted() || !impl_->local_server || !impl_->local_server->IsStarted()) {
    return Failure::Of(Err::NotStarted, "media_relay not started");
  }
  const std::string local_peer = runtime_.LocalPeerId();
  if (local_peer.empty()) {
    return Failure::Of(Err::NotStarted, "amp media-relay: missing local peer id");
  }
  std::optional<MediaRelaySeatAnswer> answer;
  uint64_t cuts_before = 0;
  {
    std::unique_lock lock(impl_->mu);
    cuts_before = impl_->seat_cuts;
    answer = impl_->CallSeat(lock, seat, local_peer, MediaRelaySeatAsk::NameAndKey); // inline, `mu` released
  }
  if (!answer || !answer->seat_key) {
    return Failure::Of(Err::NoSeatAnswer, "media-relay: no seat answer for this relay");
  }
  // io → mu, as the io tick: replacing a remote attach closes its channels, on the link, under the io lock.
  return runtime_.WithIoLock([&]() -> MediaRelayRoe<MediaRelayAttachResult> {
    std::lock_guard lock(impl_->mu);
    if (impl_->seat_cuts != cuts_before) { // a Detach or Stop came while the function was asked: no seat
      return Failure::Of(Err::Aborted, "media-relay: detached while the seat was asked for");
    }
    if (!impl_->local_server->LocalSeatedAt(answer->name, local_peer)) {
      impl_->DetachClientLocked();
    }
    auto attached =
        impl_->local_server->AttachLocalSeat(answer->name, *answer->seat_key, local_peer, std::move(on_frame));
    if (attached) {
      impl_->local_server->SetLocalRepairHandler(impl_->on_repair_);
      if (impl_->on_publisher_) {
        impl_->local_server->SetLocalPublishersHandler(impl_->LocalPublishersHandler());
      }
      impl_->client_.seat = MediaRelaySeatHandle{impl_->next_seat.fetch_add(1, std::memory_order_relaxed)};
      impl_->client_.seat_fn = std::move(seat);
      impl_->client_.seat_version = kMediaRelaySeatWireVersion;
      impl_->client_.seat_name = answer->name;
      impl_->client_.relay_peer_id = local_peer;
      impl_->client_.local_seat = true;
      attached->seat = impl_->client_.seat;
    }
    return attached;
  });
}

void MediaRelayClientCoordinator::SetPublisherHandler(
    std::function<void(uint32_t stream_id, bool joined)> on_publisher) {
  std::lock_guard lock(impl_->mu);
  const bool was_set = static_cast<bool>(impl_->on_publisher_);
  impl_->on_publisher_ = std::move(on_publisher);
  if (impl_->local_server && impl_->local_server->IsLocalAttached() &&
      was_set != static_cast<bool>(impl_->on_publisher_)) {
    impl_->local_server->SetLocalPublishersHandler(impl_->on_publisher_ ? impl_->LocalPublishersHandler() : nullptr);
  }
}

void MediaRelayClientCoordinator::SetRepairHandler(std::function<void(uint16_t, std::vector<uint32_t>)> on_repair) {
  std::lock_guard lock(impl_->mu);
  impl_->on_repair_ = std::move(on_repair);
  if (impl_->local_server && impl_->local_server->IsLocalAttached()) {
    impl_->local_server->SetLocalRepairHandler(impl_->on_repair_);
  }
}

MediaRelayRoe<void> MediaRelayClientCoordinator::RequestRepair(const uint32_t stream_id, const uint16_t channel_id,
                                                               std::vector<uint32_t> seqs) {
  if (seqs.empty()) {
    return {};
  }
  std::shared_ptr<pp::amp::ChannelSession> channel;
  {
    std::lock_guard lock(impl_->mu);
    if (impl_->local_server && impl_->local_server->RepairLocal(stream_id, channel_id, seqs)) {
      return {};
    }
    if (!impl_->client_.channel) {
      return Failure::Of(Err::NotAttached, "not attached");
    }
    channel = impl_->client_.channel;
  }
  common::Object repair;
  repair.set("v", int64_t{kMediaRelayWireVersion});
  repair.set("op", "repair");
  repair.setJsonUInt("stream_id", stream_id);
  repair.setJsonUInt("channel_id", channel_id);
  repair.set("seqs", RepairSeqsToJson(seqs));
  // Written on the io lane, outside `mu`, posted (as Subscribe): a request lost with the channel is asked again.
  impl_->PostIo([channel, body = JsonToBody(common::DumpJson(repair))]() { (void)channel->Send(body); });
  return {};
}

MediaRelayRoe<void> MediaRelayClientCoordinator::Subscribe(const uint32_t stream_id, const uint16_t channel_id) {
  const uint64_t key = MediaRelaySubKey(stream_id, channel_id);
  std::shared_ptr<pp::amp::ChannelSession> channel;
  {
    std::lock_guard lock(impl_->mu);
    if (impl_->local_server && impl_->local_server->SubscribeLocal(stream_id, channel_id)) {
      return {};
    }
    if (impl_->client_.subscriptions.count(key) != 0) {
      return {};
    }
    if (!impl_->client_.channel) {
      return Failure::Of(Err::NotAttached, "not attached");
    }
    impl_->client_.subscriptions.insert(key);
    channel = impl_->client_.channel;
  }
  common::Object sub;
  sub.set("v", int64_t{kMediaRelayWireVersion});
  sub.set("op", "subscribe");
  sub.setJsonUInt("stream_id", stream_id);
  sub.setJsonUInt("channel_id", channel_id);
  // Written on the io lane, outside `mu` (see SendFrame), posted: the caller (a call's owner, a viewer) never waits for
  // the lane's turn. A write the channel refuses means it failed: the subscription is dropped there,
  // and the channel's loss reaches the caller as a transport loss.
  impl_->PostIo([impl = impl_.get(), key, channel, body = JsonToBody(common::DumpJson(sub))]() {
    if (!channel->Send(body)) {
      std::lock_guard lock(impl->mu);
      impl->client_.subscriptions.erase(key);
    }
  });
  return {};
}

MediaRelayRoe<void> MediaRelayClientCoordinator::Unsubscribe(const uint32_t stream_id, const uint16_t channel_id) {
  const uint64_t key = MediaRelaySubKey(stream_id, channel_id);
  std::shared_ptr<pp::amp::ChannelSession> channel;
  {
    std::lock_guard lock(impl_->mu);
    if (impl_->local_server && impl_->local_server->UnsubscribeLocal(stream_id, channel_id)) {
      return {};
    }
    // Erased first: a frame of it already on its way is dropped by the reader (it checks the set).
    if (impl_->client_.subscriptions.erase(key) == 0 || !impl_->client_.channel) {
      return {};
    }
    channel = impl_->client_.channel;
  }
  common::Object unsub;
  unsub.set("v", int64_t{kMediaRelayWireVersion});
  unsub.set("op", "unsubscribe");
  unsub.setJsonUInt("stream_id", stream_id);
  unsub.setJsonUInt("channel_id", channel_id);
  // Written on the io lane, outside `mu` (see SendFrame), posted: never waiting for its turn. Lost
  // with the channel: the relay drops the subscription with the participant anyway.
  impl_->PostIo([channel, body = JsonToBody(common::DumpJson(unsub))]() { (void)channel->Send(body); });
  return {};
}

MediaRelayRoe<void> MediaRelayClientCoordinator::SendFrame(const MediaDataFrame& frame) {
  std::shared_ptr<pp::amp::ChannelSession> channel;
  {
    std::lock_guard lock(impl_->mu);
    // The data lane only (best effort: a lost packet costs this frame only). Never the control channel: there a
    // frame is resent and waits behind the ones before it, arriving later and later.
    channel = impl_->client_.data_channel;
    if (!channel && impl_->client_.channel) {
      // Attached to a remote hop, the lane opening or reopening: lost now, never late.
      impl_->lane_wait_drops.fetch_add(1, std::memory_order_relaxed);
      return {};
    }
  }
  if (!channel) {
    // Local hop: the server fans out from our participant (outside `mu`; Fanout locks internally).
    if (impl_->local_server && impl_->local_server->SendLocal(frame)) {
      return {};
    }
    return Failure::Of(Err::NotAttached, "not attached");
  }
  // The channel session is io-affine: the enqueue runs on the io lane, posted from the sender (the engine's capture
  // thread), never waiting for the lane's turn, or they race the mesh pump on the same mux (failed
  // writes, SIGSEGV). And not under `mu`: a failed write fails the channel synchronously, and its closed callback
  // (HandleClientTransportLost) takes `mu`. Order: io lock → mu, as the io tick.
  auto body = std::make_shared<std::vector<uint8_t>>(EncodeMediaDataFrame(frame));
  if (!impl_->frame_poster.Post(runtime_,
                                MediaLaneQueueOf(frame.channel_id, frame.channel_type == MediaChannelType::Forward),
                                [channel, body, cls = MediaTrafficClassOf(frame.channel_id, frame.channel_type)] {
                                  return static_cast<bool>(channel->Send(std::move(*body), cls));
                                })) {
    return Failure::Of(Err::NotAttached, "send queue full");
  }
  return {};
}

void MediaRelayClientCoordinator::Detach() {
  // Client state is cleared synchronously under `mu` (no deferred raw-this PostIo), but the channels
  // — the control channel and the data lane — close after `mu` is released: closing reaches the hop's
  // link under the mesh runtime lock, and the io tick (TickDeadlines) holds that lock while it takes
  // `mu` — closing under `mu` was a lock-order inversion. The data lane once closed under `mu` and a
  // leaving member hung (lab, 2026-11-03; ADetachOnAnotherThreadClosesTheDataLaneUnderTheIoLock).
  std::shared_ptr<pp::amp::ChannelSession> closing;
  std::shared_ptr<pp::amp::ChannelSession> closing_lane;
  {
    std::unique_lock lock(impl_->mu);
    closing = std::move(impl_->client_.channel);
    closing_lane = std::move(impl_->client_.data_channel);
    impl_->CutSeatsLocked(); // no seat function is called again ...
    impl_->DetachClientLocked();
    if (closing) {
      impl_->NotifyClientObserversLocked(MediaRelayClientLoss::Detached);
    }
    impl_->WaitSeatCalls(lock); // ... and none still runs when Detach returns
  }
  if (closing || closing_lane) {
    runtime_.WithIoLock([&]() {
      CloseQuietSlot(closing_lane);
      CloseQuietSlot(closing);
    });
  }
}

bool MediaRelayClientCoordinator::IsAttached() const {
  std::lock_guard lock(impl_->mu);
  return impl_->RemoteAttachedLocked() || (impl_->local_server && impl_->local_server->IsLocalAttached());
}

bool MediaRelayClientCoordinator::IsLocalHopAttached() const {
  std::lock_guard lock(impl_->mu);
  return impl_->local_server && impl_->local_server->IsLocalAttached();
}

double MediaRelayClientCoordinator::PathPressure() const {
  return 0.0;
} // not reported yet

std::optional<pp::amp::LinkSendBudget> MediaRelayClientCoordinator::SendBudget() const {
  std::string relay_key;
  {
    std::lock_guard lock(impl_->mu);
    if (impl_->client_.channel) {
      relay_key = impl_->client_.hop_peer_key;
    }
  }
  if (relay_key.empty()) {
    return std::nullopt; // detached, or on this device's own hop
  }
  const auto link = runtime_.PublishedLinkByDialKey(relay_key); // not under `mu` (the lane takes it)
  return link ? runtime_.SendBudget(*link) : std::nullopt;
}

MediaRelayClientHealth MediaRelayClientCoordinator::HealthSnapshot() const {
  MediaRelayClientHealth health;
  std::string relay_key;
  {
    std::lock_guard lock(impl_->mu);
    health.attached = impl_->RemoteAttachedLocked() || (impl_->local_server && impl_->local_server->IsLocalAttached());
    health.data_lane = impl_->client_.data_channel != nullptr;
    health.lane_wait_drops = impl_->lane_wait_drops.load(std::memory_order_relaxed);
    if (impl_->client_.channel) {
      relay_key = impl_->client_.hop_peer_key;
    }
  }
  if (relay_key.empty()) {
    return health; // detached, or on this device's own hop: no link to a relay
  }
  // What the io lane published (no io lock off the lane: read after every task of the call's owner),
  // and not under `mu` (IO callbacks take `mu` inside the lane).
  const auto link = runtime_.PublishedLinkByDialKey(relay_key);
  if (!link) {
    return health;
  }
  if (const auto stats = runtime_.PublishedConnectionStats(*link)) {
    health.link_available = true;
    health.link_id = link->id.value;
    health.reliable_sent = stats->reliable_sent;
    health.retransmits = stats->retransmits;
    health.srtt_ms = stats->srtt_ms;
  }
  return health;
}

} // namespace pp::mesh
