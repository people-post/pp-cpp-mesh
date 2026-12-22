#include "mesh/l4/circuit/client/CircuitClientCoordinator.h"
#include "amp/link/IoLaneMutex.h"

#include "mesh/l4/circuit/CircuitChannelPolicy.h"

#include "mesh/l4/shared/ChannelSessionSlot.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"
#include "common/LogText.h"
#include "common/ValueJson.h"
#include "mesh/shared/AmpChannelOpen.h"
#include "common/Lifetime.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <unordered_map>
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

using Err = CircuitClientCoordinator::Err;
using Failure = CircuitClientCoordinator::Failure;

Failure Aborted() {
  return Failure::Of(Err::Aborted, "circuit-relay aborted");
}

} // namespace

CircuitClientCoordinator::Failure CircuitClientCoordinator::WrapLinkFailure(const pp::amp::LinkFailure& link) {
  using LinkErr = pp::amp::LinkErr;
  // A relay of another link version needs an update, like one that does not read our circuit version: circuit
  // reach holds it back as a refusal, not as a relay it could not reach.
  const Err code = link.GetCode() == LinkErr::EndpointNotRegistered ? Err::RelayNoEndpoint
                   : link.GetCode() == LinkErr::ChannelOpenFailed   ? Err::ChannelFailed
                   : link.GetCode() == LinkErr::VersionMismatch     ? Err::VersionMismatch
                                                                    : Err::RelayLinkFailed;
  return Failure::Of(code, detail::AppendFrom("circuit-relay: relay link failed", "link", link.message));
}

CircuitClientCoordinator::Failure CircuitClientCoordinator::FromRefusal(const CircuitRefusal refusal,
                                                                        const std::string& relay_text) {
  Err code = Err::RelayRefused;
  switch (refusal) {
    case CircuitRefusal::TargetNotReserved:
      code = Err::TargetNotReserved;
      break;
    case CircuitRefusal::TargetUnreachable:
      code = Err::TargetUnreachable;
      break;
    case CircuitRefusal::Busy:
      code = Err::RelayBusy;
      break;
    case CircuitRefusal::BadVersion:
      code = Err::VersionMismatch;
      break;
    case CircuitRefusal::Refused:
    case CircuitRefusal::NotReady:
    case CircuitRefusal::BadRequest:
    case CircuitRefusal::Generic:
    case CircuitRefusal::Ok:
      code = Err::RelayRefused;
      break;
  }
  return Failure::Of(code,
                     detail::AppendFrom("circuit-relay: refused", "relay",
                                        relay_text.empty() ? std::string("circuit-relay bridge refused") : relay_text));
}

struct CircuitClientCoordinator::Impl {
  pp::amp::AmpRuntime* runtime = nullptr;
  mutable std::mutex mu;
  /** The relays' levels as they say them (MeshHost's); null: not kept. */
  std::atomic<PeerLoadBook*> loads{nullptr};
  std::atomic<bool> started{false};
  std::atomic<bool> stopped{true};
  std::atomic<uint64_t> next_id{1};
  pp::amp::AmpRuntime::IoTickId io_tick_id = 0;
  /** PostIo(raw Impl*) — Invalidate on AbortInflight (Stop calls Abort). */
  pp::Lifetime deferred;
  /** IoTick — Invalidate only on Stop (survives mid-life Abort). */
  pp::Lifetime lifetime;

  /** One bridge or reserve request on a relay (the near channel is ours ↔ relay). */
  struct Tunnel {
    CircuitTunnelId id;
    CircuitTunnelPhase phase = CircuitTunnelPhase::Idle;
    Clock::time_point deadline{};
    CircuitBridgeTarget target;
    std::string relay_peer_key;
    std::string resolved_multiaddr;
    std::shared_ptr<pp::amp::ChannelSession> near_session;
    FrameHandler on_payload;
    ClosedCallback on_closed;
    BridgeFinished on_finished;
    bool finished = false;
    bool local_cancel = false;
    bool is_reserve = false;
  };

  std::unordered_map<uint64_t, std::unique_ptr<Tunnel>> tunnels;
  /**
   * Live Reserved tunnels per relay key. The relay never talks first, so a cold relay link idles
   * past the 5 s ADP liveness window and is evicted with the reservation (dogfooding, 2026-09-24:
   * "Couldn't connect"). Hot while ≥ 1 reservation is held.
   */
  std::unordered_map<std::string, int> reserved_relays;
  std::function<void()> on_parked_changed;

  void PostIo(std::function<void()> task) {
    if (!runtime || !task) {
      return;
    }
    // Exclusive deferred-self post: Invalidate on Abort/Stop makes queued raw-this work no-op.
    deferred.Post([rt = runtime](std::function<void()> t) { rt->PostToIo(std::move(t)); }, std::move(task));
  }

  /** Finish / reserve notify: callback-only (no Impl*) — do not gate on deferred. */
  void PostFinishCb(std::function<void()> task) {
    if (!runtime || !task) {
      return;
    }
    runtime->PostToIo(std::move(task));
  }

  Tunnel* Find(const CircuitTunnelId id) {
    auto it = tunnels.find(id.value);
    return it == tunnels.end() ? nullptr : it->second.get();
  }

  const Tunnel* Find(const CircuitTunnelId id) const {
    auto it = tunnels.find(id.value);
    return it == tunnels.end() ? nullptr : it->second.get();
  }

  void ScheduleWhenChannelOpen(std::string peer_key, const uint32_t channel_id, const Clock::time_point deadline,
                               std::function<void(bool open)> done) {
    if (!done) {
      return;
    }
    if (stopped.load(std::memory_order_acquire) || !runtime || peer_key.empty()) {
      done(false);
      return;
    }
    AmpAwaitChannelOpen(
        *runtime, peer_key, channel_id, deadline,
        [done = std::move(done)](const pp::amp::ChannelOpenRoe& opened) { done(static_cast<bool>(opened)); });
  }

  /** A link under `key` (its dial key, else its PeerId), in any phase. */
  bool HasLink(const std::string& key) const { return runtime->SnapshotByDialKey(key).handle.valid(); }

  /**
   * The relay's link went: tear the tunnel down.
   * Do not treat HasLink(key)==false alone as lost: ADP links are often under inbound:…
   * or dial aliases while the tunnel key is PeerId ([A024] / dogfood dual-NAT). Match
   * the call's grace while a dialable endpoint remains during Open/WaitAck.
   */
  bool PeerLinkMissing(const Tunnel& tunnel) const {
    if (!runtime || !tunnel.near_session || tunnel.relay_peer_key.empty()) {
      return false;
    }
    const std::string& relay = tunnel.relay_peer_key;
    if (!runtime->LinksOfPeer(relay).empty() || HasLink(relay)) {
      return false;
    }
    const bool dialing =
        tunnel.phase == CircuitTunnelPhase::OutboundOpen || tunnel.phase == CircuitTunnelPhase::WaitAck;
    return !(dialing && runtime->GetLinkSnapshot(relay).has_endpoint);
  }

  /**
   * Io tick: tunnels whose link went (a poll: link drops are activity, so the runtime runs it soon after one) or
   * whose deadline passed. Returns how soon the next deadline is (AmpRuntime::kIoTickIdle: none).
   */
  std::chrono::milliseconds TickDeadlines() {
    const auto now = Clock::now();
    std::vector<CircuitTunnelId> timed_out;
    std::vector<CircuitTunnelId> link_lost;
    auto next = Clock::time_point::max();
    {
      std::lock_guard lock(mu);
      for (auto& [_, tunnel] : tunnels) {
        if (!tunnel || tunnel->finished || tunnel->phase == CircuitTunnelPhase::Closing) {
          continue;
        }
        if (PeerLinkMissing(*tunnel)) {
          link_lost.push_back(tunnel->id);
          continue;
        }
        if (tunnel->deadline.time_since_epoch().count() == 0) {
          continue;
        }
        if (tunnel->phase == CircuitTunnelPhase::Reserved ||
            (CircuitTunnelPhaseIsActive(tunnel->phase) && tunnel->phase != CircuitTunnelPhase::Bridging)) {
          if (now >= tunnel->deadline) {
            timed_out.push_back(tunnel->id);
          } else {
            next = std::min(next, tunnel->deadline);
          }
        }
      }
    }
    for (const auto id : link_lost) {
      std::lock_guard lock(mu);
      if (auto* tunnel = Find(id); tunnel && tunnel->phase != CircuitTunnelPhase::Closing) {
        TearDown(*tunnel, false, false, Failure::Of(Err::Closed, "circuit-relay peer link lost"));
      }
    }
    for (const auto id : timed_out) {
      std::lock_guard lock(mu);
      if (auto* tunnel = Find(id)) {
        TearDown(*tunnel, false, false,
                 Failure::Of(Err::Timeout, tunnel->is_reserve ? "circuit-relay reserve timed out"
                                                              : "circuit-relay bridge timed out"));
      }
    }
    return next == Clock::time_point::max() ? pp::amp::AmpRuntime::kIoTickIdle
                                            : std::chrono::ceil<std::chrono::milliseconds>(next - now);
  }

  void Finish(Tunnel& tunnel, BridgeRoe result) {
    if (tunnel.finished) {
      return;
    }
    tunnel.finished = true;
    auto cb = std::move(tunnel.on_finished);
    tunnel.on_finished = nullptr;
    if (!cb) {
      return;
    }
    // Callers hold Impl::mu. try_relay → StartBridge → OpenChannel must not re-enter under lock
    // (dogfooding: hop give-up). Deliver on the IO queue after TearDown returns.
    PostFinishCb([cb = std::move(cb), result = std::move(result)]() mutable { cb(std::move(result)); });
  }

  void NoteReserveHeld(const std::string& relay_key) {
    if (++reserved_relays[relay_key] == 1) {
      runtime->MarkHot(relay_key);
      PostFinishCb(on_parked_changed);
    }
  }

  void NoteReserveReleased(Tunnel& tunnel, const bool local_cancel) {
    if (!tunnel.is_reserve || tunnel.phase != CircuitTunnelPhase::Reserved) {
      return;
    }
    auto it = reserved_relays.find(tunnel.relay_peer_key);
    if (it == reserved_relays.end()) {
      return;
    }
    if (--it->second <= 0) {
      reserved_relays.erase(it);
      // The last park held here ended, not by our cancel (a renewal overlaps the one it replaces, so the count stays
      // above 0): the relay lost us — crashed or restarted. What it said of its park is from before, and a restarted
      // relay holds nothing: forget it, so the next round asks again instead of skipping an old "full" for 2 min.
      if (!local_cancel) {
        if (PeerLoadBook* book = loads.load(std::memory_order_acquire)) {
          book->Forget(tunnel.relay_peer_key, MeshService::Park);
        }
      }
      runtime->ClearWarm(tunnel.relay_peer_key);
      PostFinishCb(on_parked_changed);
    }
  }

  /**
   * Requires `mu`. A finished (bridged) tunnel only leaves the table: its session belongs to the
   * consumer that adopted it (AmpCircuitHopRegistry). Otherwise close the near channel and report.
   */
  void TearDown(Tunnel& tunnel, const bool suppress_notify, const bool local_cancel, Failure failure) {
    NoteReserveReleased(tunnel, local_cancel || tunnel.local_cancel);
    if (tunnel.finished) {
      tunnels.erase(tunnel.id.value);
      return;
    }
    tunnel.local_cancel = local_cancel || tunnel.local_cancel;
    tunnel.phase = CircuitTunnelPhase::Closing;
    if (tunnel.near_session) {
      CloseQuietSlot(tunnel.near_session);
    }
    const bool aborted = (suppress_notify || local_cancel) && failure.message.empty();
    Finish(tunnel, aborted ? Aborted() : std::move(failure));
    tunnels.erase(tunnel.id.value);
  }

  /** Requires `mu`. The relay's ack to our bridge / reserve request. */
  bool HandleAck(Tunnel& tunnel, const std::vector<uint8_t>& frame) {
    auto root = common::TryParseObject(BodyToJson(frame));
    if (!root) {
      TearDown(tunnel, false, false, Failure::Of(Err::BadReply, "invalid circuit-relay ack"));
      return false;
    }
    const bool ack_ok = root->getIf<bool>("ok").value_or(false);
    if (PeerLoadBook* book = loads.load(std::memory_order_acquire)) {
      NoteReplyLoads(*book, tunnel.relay_peer_key, tunnel.is_reserve ? MeshService::Park : MeshService::Relay, *root,
                     PeerLoadBook::NowMs());
    }
    const auto decision = DecideCircuitBridgeAck(CircuitBridgeAckContext{.phase = tunnel.phase, .ack_ok = ack_ok});
    if (decision == CircuitBridgeAckDecision::IgnoreStale) {
      return true;
    }
    if (decision == CircuitBridgeAckDecision::Fail) {
      const std::string text = logging::LogOutsideText(root->getString("error").value_or("")); // the relay's words
      TearDown(tunnel, false, false, FromRefusal(CircuitRefusalFromAck(root->getString("code").value_or("")), text));
      return false;
    }
    tunnel.resolved_multiaddr = root->getString("resolved_multiaddr").value_or("");
    // Answered: the request no longer holds the relay link up (a held park does, NoteReserveHeld; a bridge's nested
    // link does, by the tier it carries).
    (void)tunnel.near_session->SetKeepaliveTier(pp::amp::KeepaliveTier::None);
    CircuitTunnelBridgeResult ok;
    ok.session = tunnel.near_session;
    if (tunnel.is_reserve) {
      tunnel.phase = CircuitTunnelPhase::Reserved;
      NoteReserveHeld(tunnel.relay_peer_key);
      // Notify once; keep tunnel + session until Cancel / TTL (do not mark finished).
      if (tunnel.on_finished) {
        auto cb = std::move(tunnel.on_finished);
        tunnel.on_finished = nullptr;
        PostFinishCb([cb = std::move(cb), ok = std::move(ok)]() mutable { cb(std::move(ok)); });
      }
      return true;
    }
    // The relay splices; locally the near channel is the whole tunnel (payload handler stays on
    // it, no ChannelBridge here).
    tunnel.phase = CircuitTunnelPhase::Bridging;
    ok.resolved_multiaddr = tunnel.resolved_multiaddr;
    ok.relay_takes_tiers = root->getIf<bool>("tiers").value_or(false);
    Finish(tunnel, std::move(ok));
    return true;
  }

  /** Binds the near channel on `link` into tunnel.near_session (empty when that link is gone or not connected). */
  void BindNear(Tunnel& tunnel, const pp::amp::LinkHandle link, const uint32_t channel_id) {
    const CircuitTunnelId id = tunnel.id;
    tunnel.near_session = runtime->BindChannel(
        link, channel_id, CircuitPendingRequestPolicy(CircuitTargetChannelPolicy(tunnel.target.target_protocol)),
        [this, id](Roe<std::vector<uint8_t>> frame) {
          std::lock_guard lock(mu);
          auto* tunnel = Find(id);
          if (!tunnel) {
            return false;
          }
          if (!frame) {
            TearDown(*tunnel, false, false, Failure::Of(Err::Closed, "circuit-relay bridge failed"));
            return false;
          }
          if (tunnel->phase == CircuitTunnelPhase::WaitAck) {
            return HandleAck(*tunnel, *frame);
          }
          if (tunnel->phase == CircuitTunnelPhase::Bridging && tunnel->on_payload) {
            return tunnel->on_payload(std::move(frame));
          }
          return true;
        },
        [this, id](const auto& reason) {
          std::lock_guard lock(mu);
          auto* tunnel = Find(id);
          if (!tunnel) {
            return;
          }
          if (tunnel->on_closed) {
            tunnel->on_closed(reason);
          }
          if (tunnel->finished) {
            // Bridged (or a held reservation): nothing to report, but the record must go — the
            // close decision ignores finished tunnels, so each one stayed until Stop.
            TearDown(*tunnel, /*suppress_notify=*/true, /*local_cancel=*/false, Failure{});
            return;
          }
          const auto decision = DecideCircuitTunnelClose(CircuitTunnelCloseContext{
              .phase = tunnel->phase,
              .local_cancel = tunnel->local_cancel,
              .remote_terminal = true,
              .finished = tunnel->finished,
          });
          if (decision == CircuitTunnelCloseDecision::Ignore) {
            return;
          }
          TearDown(*tunnel, decision == CircuitTunnelCloseDecision::SuppressNotify, tunnel->local_cancel,
                   tunnel->local_cancel ? Aborted() : Failure::Of(Err::Closed, "circuit-relay channel closed"));
        });
  }

  std::string RequestJson(const Tunnel& tunnel) const {
    common::Object request;
    request.set("v", int64_t{kCircuitWireVersion});
    request.set("op", tunnel.is_reserve ? "reserve" : "bridge");
    request.set("timeout_ms",
                int64_t{std::max<int64_t>(
                    1, std::chrono::duration_cast<std::chrono::milliseconds>(tunnel.deadline - Clock::now()).count())});
    if (!tunnel.is_reserve) {
      if (!tunnel.target.target_peer_id.empty()) {
        request.set("target_peer_id", tunnel.target.target_peer_id);
      }
      if (!tunnel.target.target_multiaddr.empty()) {
        request.set("target_multiaddr", tunnel.target.target_multiaddr);
      }
      request.set("target_protocol", tunnel.target.target_protocol);
      if (const char* standby = CircuitStandbyPriorityWire(tunnel.target.standby_priority)) {
        request.set("standby_priority", std::string(standby));
      }
      if (tunnel.target.carrier_tier != 0) {
        request.set("tier", int64_t{tunnel.target.carrier_tier});
      }
    }
    return common::DumpJson(request);
  }

  void BeginOutbound(Tunnel& tunnel) {
    tunnel.phase = CircuitTunnelPhase::OutboundOpen;
    const CircuitTunnelId id = tunnel.id;
    const std::string relay_key = tunnel.relay_peer_key;
    const auto deadline = tunnel.deadline;
    const std::string request_json = RequestJson(tunnel);

    // Must not hold mu across OpenChannel — callback may run synchronously.
    runtime->OpenChannel(
        relay_key, kCircuitRelayProtocolId,
        CircuitPendingRequestPolicy(tunnel.is_reserve ? pp::amp::CircuitTunnelChannelPolicy()
                                                      : CircuitTargetChannelPolicy(tunnel.target.target_protocol)),
        [this, id, relay_key, deadline, request_json](pp::amp::ChannelRoe channel) {
          uint32_t channel_id = 0;
          {
            std::lock_guard lock(mu);
            auto* tunnel = Find(id);
            if (!tunnel) {
              return;
            }
            if (!channel) {
              TearDown(*tunnel, false, false, WrapLinkFailure(channel.error()));
              return;
            }
            if (!HasLink(relay_key)) {
              TearDown(*tunnel, false, false,
                       Failure::Of(Err::ChannelFailed, "amp circuit-relay: channel open failed"));
              return;
            }
            channel_id = *channel;
          }
          ScheduleWhenChannelOpen(
              relay_key, channel_id, deadline, [this, id, relay_key, channel_id, request_json](const bool open) {
                std::shared_ptr<pp::amp::ChannelSession> near;
                {
                  std::lock_guard lock(mu);
                  auto* tunnel = Find(id);
                  if (!tunnel) {
                    return;
                  }
                  if (open) {
                    BindNear(*tunnel, runtime->SnapshotByDialKey(relay_key).handle, channel_id);
                  }
                  if (!tunnel->near_session) {
                    TearDown(*tunnel, false, false,
                             Failure::Of(Err::ChannelFailed, "amp circuit-relay: channel open failed"));
                    return;
                  }
                  tunnel->phase = CircuitTunnelPhase::WaitAck;
                  near = tunnel->near_session;
                }
                // Not under mu: a write that fails at once closes the channel inline, and its closed
                // callback (BindNear) takes mu — the I/O thread deadlocked on itself (hard-lab flip).
                if (!near->Send(JsonToBody(request_json))) {
                  std::lock_guard lock(mu);
                  if (auto* tunnel = Find(id)) {
                    TearDown(*tunnel, false, false,
                             Failure::Of(Err::ChannelFailed, "failed to send circuit-relay bridge request"));
                  }
                }
              });
        });
  }

  /** Posts `on_finished` its failure and returns true when a request cannot start. */
  bool RefuseStart(const std::string& relay_peer_key, BridgeFinished& on_finished) {
    std::optional<Failure> why;
    if (!started.load(std::memory_order_acquire)) {
      why = Failure::Of(Err::NotStarted, "amp circuit-relay service not started");
    } else if (!runtime->GetLinkSnapshot(relay_peer_key).has_endpoint) {
      why = Failure::Of(Err::RelayNoEndpoint, "relay peer endpoint not registered");
    }
    if (!why) {
      return false;
    }
    if (on_finished) {
      runtime->PostToIo([on_finished = std::move(on_finished), why = *why]() mutable { on_finished(why); });
    }
    return true;
  }

  CircuitTunnelId Launch(std::unique_ptr<Tunnel> tunnel) {
    const CircuitTunnelId id{next_id.fetch_add(1, std::memory_order_relaxed)};
    tunnel->id = id;
    PostIo([this, tunnel = std::shared_ptr<Tunnel>(std::move(tunnel))]() mutable {
      Tunnel* raw = nullptr;
      {
        std::lock_guard lock(mu);
        auto owned = std::make_unique<Tunnel>(std::move(*tunnel));
        raw = owned.get();
        tunnels[raw->id.value] = std::move(owned);
      }
      BeginOutbound(*raw);
    });
    return id;
  }
};

CircuitClientCoordinator::CircuitClientCoordinator(pp::amp::AmpRuntime& runtime)
    : impl_(std::make_unique<Impl>()), runtime_(runtime) {
  impl_->runtime = &runtime_;
}

CircuitClientCoordinator::~CircuitClientCoordinator() {
  Stop();
}

void CircuitClientCoordinator::Start() {
  if (impl_->started.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  impl_->stopped.store(false, std::memory_order_release);
  auto tick =
      impl_->lifetime.Bind([impl = impl_.get()](std::chrono::milliseconds* due) { *due = impl->TickDeadlines(); });
  impl_->io_tick_id = runtime_.AddIoDueTick([tick = std::move(tick)] {
    auto due = pp::amp::AmpRuntime::kIoTickIdle; // stopped: nothing due
    tick(&due);
    return due;
  });
}

void CircuitClientCoordinator::Stop() {
  if (!impl_->started.load(std::memory_order_acquire) && impl_->stopped.load(std::memory_order_acquire)) {
    return;
  }
  impl_->started.store(false, std::memory_order_release);
  impl_->stopped.store(true, std::memory_order_release);
  runtime_.RemoveIoTick(impl_->io_tick_id);
  impl_->io_tick_id = 0;
  AbortInflight();
  impl_->lifetime.Invalidate();
}

bool CircuitClientCoordinator::HoldsReservation(const std::string& relay_peer_key) const {
  std::lock_guard lock(impl_->mu);
  return impl_->reserved_relays.contains(relay_peer_key);
}

bool CircuitClientCoordinator::IsStarted() const {
  return impl_->started.load(std::memory_order_acquire);
}

void CircuitClientCoordinator::AbortInflight() {
  pp::amp::IoLaneMutex::SetupScope teardown; // Leave / shutdown: may wait off the lane (#816)
  // Null Finish cbs: CircuitRendezvousCoordinator / AmpCircuitHopReach may already be destroyed
  // (hard-w5 offerer SIGSEGV after Leave). Reach uses AbortPending gen; reserve cbs use
  // CircuitRendezvousCoordinator Lifetime.
  // Lock order is strand → mu (IO callbacks hold the strand). Off-IO callers (quit / Leave on the
  // UI thread) take the strand first: mu → ClearWarm (strand) deadlocked against MeshPump's
  // TickDeadlines (strand → mu) — pp-call-probe teardown hang, 2026-09-25.
  runtime_.WithIoLock([this]() {
    std::lock_guard lock(impl_->mu);
    std::vector<uint64_t> ids;
    for (auto& [id, _] : impl_->tunnels) {
      ids.push_back(id);
    }
    for (const auto id : ids) {
      if (auto* tunnel = impl_->Find(CircuitTunnelId{id})) {
        tunnel->on_finished = nullptr;
        impl_->TearDown(*tunnel, true, true, Aborted());
      }
    }
  });
  // Poison already-queued PostIo(self) work; new posts after this capture a fresh snap.
  impl_->deferred.Invalidate();
}

CircuitTunnelId CircuitClientCoordinator::StartBridge(const std::string& relay_peer_key,
                                                      const CircuitBridgeTarget& target_in, FrameHandler on_payload,
                                                      ClosedCallback on_closed, BridgeFinished on_finished,
                                                      const int timeout_ms) {
  if (impl_->started.load(std::memory_order_acquire) && target_in.target_multiaddr.empty() &&
      target_in.target_peer_id.empty()) {
    if (on_finished) {
      runtime_.PostToIo([on_finished = std::move(on_finished)]() mutable {
        on_finished(Failure::Of(Err::BadRequest, "missing circuit bridge target"));
      });
    }
    return {};
  }
  if (impl_->RefuseStart(relay_peer_key, on_finished)) {
    return {};
  }
  auto tunnel = std::make_unique<Impl::Tunnel>();
  tunnel->relay_peer_key = relay_peer_key;
  tunnel->target = target_in;
  if (tunnel->target.target_protocol.empty()) {
    tunnel->target.target_protocol = kCircuitRelayProtocolId;
  }
  tunnel->on_payload = std::move(on_payload);
  tunnel->on_closed = std::move(on_closed);
  tunnel->on_finished = std::move(on_finished);
  tunnel->deadline = Clock::now() + std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 8000);
  return impl_->Launch(std::move(tunnel));
}

void CircuitClientCoordinator::SetPeerLoadBook(PeerLoadBook* book) {
  impl_->loads.store(book, std::memory_order_release);
}

CircuitTunnelId CircuitClientCoordinator::StartReserve(const std::string& relay_peer_key, BridgeFinished on_finished,
                                                       const int timeout_ms) {
  if (impl_->RefuseStart(relay_peer_key, on_finished)) {
    return {};
  }
  auto tunnel = std::make_unique<Impl::Tunnel>();
  tunnel->is_reserve = true;
  tunnel->relay_peer_key = relay_peer_key;
  tunnel->on_finished = std::move(on_finished);
  tunnel->deadline = Clock::now() + std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 30000);
  return impl_->Launch(std::move(tunnel));
}

void CircuitClientCoordinator::CancelTunnel(const CircuitTunnelId id) {
  if (!id) {
    return;
  }
  impl_->PostIo([impl = impl_.get(), id] {
    std::lock_guard lock(impl->mu);
    if (auto* tunnel = impl->Find(id)) {
      impl->TearDown(*tunnel, true, true, Aborted());
    }
  });
}

CircuitTunnelPhase CircuitClientCoordinator::Phase(const CircuitTunnelId id) const {
  std::lock_guard lock(impl_->mu);
  if (const auto* tunnel = impl_->Find(id)) {
    return tunnel->phase;
  }
  return CircuitTunnelPhase::Idle;
}

bool CircuitClientCoordinator::IsTunnelActive(const CircuitTunnelId id) const {
  return CircuitTunnelPhaseIsActive(Phase(id));
}

size_t CircuitClientCoordinator::ParkedRelayCount() const {
  std::lock_guard lock(impl_->mu);
  return impl_->reserved_relays.size();
}

void CircuitClientCoordinator::SetOnParkedChanged(std::function<void()> on_changed) {
  std::lock_guard lock(impl_->mu);
  impl_->on_parked_changed = std::move(on_changed);
}

std::vector<std::string> CircuitClientCoordinator::ParkedRelays() const {
  std::vector<std::string> relays;
  {
    std::lock_guard lock(impl_->mu);
    relays.reserve(impl_->reserved_relays.size());
    for (const auto& [relay, count] : impl_->reserved_relays) {
      (void)count;
      relays.push_back(relay);
    }
  }
  std::sort(relays.begin(), relays.end());
  return relays;
}

size_t CircuitClientCoordinator::TunnelCount() const {
  std::lock_guard lock(impl_->mu);
  return impl_->tunnels.size();
}

std::shared_ptr<pp::amp::ChannelSession> CircuitClientCoordinator::Session(const CircuitTunnelId id) const {
  std::lock_guard lock(impl_->mu);
  if (const auto* tunnel = impl_->Find(id)) {
    return tunnel->near_session;
  }
  return nullptr;
}

} // namespace pp::mesh
