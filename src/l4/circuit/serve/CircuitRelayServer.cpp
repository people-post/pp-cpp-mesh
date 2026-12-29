#include "mesh/l4/circuit/serve/CircuitRelayServer.h"

#include "mesh/l4/circuit/CircuitBridgeTarget.h"
#include "common/metrics/MetricsRegistry.h"
#include "mesh/l4/circuit/CircuitBundleLogic.h"
#include "mesh/l4/circuit/CircuitChannelPolicy.h"
#include "mesh/l4/circuit/CircuitRelayTypes.h"
#include "mesh/l4/circuit/CircuitServeDialPolicy.h"
#include "mesh/l4/shared/WireVersion.h"
#include "common/CodedFailure.h"

#include "amp/link/IoLaneMutex.h"
#include "amp/L3/ChannelBridge.h"
#include "amp/L3/ChannelSession.h"
#include "mesh/l4/shared/ChannelSessionSlot.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/Types.h"
#include "common/ValueJson.h"
#include "common/Logger.h"
#include "mesh/shared/AmpChannelOpen.h"
#include "common/Lifetime.h"
#include "common/LogText.h"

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

logging::Logger& CircuitTunnelLog() {
  static logging::Logger log = logging::getLogger("CircuitTunnel");
  return log;
}

std::vector<uint8_t> JsonToBody(const std::string& json_utf8) {
  return std::vector<uint8_t>(json_utf8.begin(), json_utf8.end());
}

std::string BodyToJson(const std::vector<uint8_t>& body) {
  return std::string(body.begin(), body.end());
}

/** A refusal: its code for the dialer's logic, its text for logs, the node's
 * level (docs/ERRORS.md). */
std::vector<uint8_t> ErrorBody(const CircuitRefusal refusal, const std::string& message,
                               const ServiceLoad load = ServiceLoad::Unknown,
                               const ServiceLoadMonitor* monitor = nullptr) {
  common::Object err;
  err.set("v", int64_t{kCircuitWireVersion});
  err.set("ok", false);
  if (const char* code = CircuitRefusalWire(refusal); *code != '\0') {
    err.set("code", std::string(code));
  }
  if (refusal == CircuitRefusal::BadVersion) {
    SetSupportedVersions(err, {kCircuitWireVersion});
  }
  err.set("error", message);
  SetLoadFields(err, load, monitor);
  return JsonToBody(common::DumpJson(err));
}

/**
 * (dial key, multiaddr) for a bridge target. `registered_key` is set when this call registered a
 * dial key that was not known before — the bridge owns it and forgets it when the tunnel ends
 * (the target peer id is dialer-supplied: one key per id ever requested, otherwise).
 */
using RefusalFailure = CodedFailure<CircuitRefusal>;

CodedRoe<std::pair<std::string, std::string>, CircuitRefusal> NormalizeAmpCircuitTarget(
    pp::amp::AmpRuntime& runtime, const CircuitBridgeTarget& target, std::string& registered_key) {
  if (target.target_multiaddr.empty() && target.target_peer_id.empty()) {
    return RefusalFailure::Of(CircuitRefusal::BadRequest, "missing circuit bridge target");
  }
  if (!target.target_multiaddr.empty()) {
    auto parsed = pp::amp::ParseAdpMultiaddr(target.target_multiaddr);
    if (!parsed) {
      return RefusalFailure::Of(CircuitRefusal::BadRequest, parsed.error().message);
    }
    const std::string peer_id = !target.target_peer_id.empty() ? target.target_peer_id : parsed->peer_id;
    if (peer_id.empty()) {
      return RefusalFailure::Of(CircuitRefusal::BadRequest, "circuit target multiaddr missing peer id");
    }
    const bool known = runtime.GetLinkSnapshot(peer_id).has_endpoint;
    // The requester's word for where the target is: unproven (docs/PEER_REACH.md § 4.2a).
    if (auto registered = runtime.RegisterEndpoint(peer_id, target.target_multiaddr, pp::amp::AddressProof::Unproven);
        !registered) {
      return RefusalFailure::Of(CircuitRefusal::BadRequest, registered.error().message);
    }
    if (!known) {
      registered_key = peer_id;
    }
    return std::make_pair(peer_id, target.target_multiaddr);
  }
  // Peer-id-only (nested call-media): H010 — live Connected only (CircuitServeDialPolicy).
  if (CircuitPeerIdOnlyHasLiveFarLeg(runtime.LinksOfPeer(target.target_peer_id).size())) {
    return std::make_pair(target.target_peer_id, std::string{});
  }
  return RefusalFailure::Of(CircuitRefusal::TargetNotReserved, std::string(kCircuitTargetPeerNotRegistered));
}

int64_t SteadyMs(const Clock::time_point t) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count();
}

} // namespace

namespace {

/** Operator metrics (circuit relay). */
struct CircuitRelayMetrics {
  MetricCounter& bridge_accepted;
  MetricCounter& bridge_refused_admission;
  MetricCounter& bridge_refused_standby_full;
  MetricCounter& reserve_accepted;
  MetricCounter& reserve_refused;
  MetricCounter& tunnels_bridged;
  MetricCounter& tunnels_failed;
  MetricHistogram& setup_seconds;
  /**
   * pp_circuit_relay_bridge_failures_total{reason}: why an admitted bridge failed (the refusal the
   * dialer hears — target_not_reserved is the "not registered" a callee not parked here causes).
   */
  std::array<MetricCounter*, kCircuitRefusalReasons.size()> bridge_failures{};

  MetricCounter& BridgeFailure(const CircuitRefusal refusal) {
    for (size_t i = 0; i < kCircuitRefusalReasons.size(); ++i) {
      if (kCircuitRefusalReasons[i] == refusal) {
        return *bridge_failures[i];
      }
    }
    return *bridge_failures.back(); // generic
  }

  /** Its series exist (at 0) from the start. */
  static CircuitRelayMetrics In(MetricsRegistry& r) {
    {
      const char* requests = "Circuit relay requests, by op and result.";
      const char* tunnels = "Circuit relay tunnels ended setup, by result.";
      CircuitRelayMetrics m{
          r.Counter("pp_circuit_relay_requests_total", requests, {{"op", "bridge"}, {"result", "accepted"}}),
          r.Counter("pp_circuit_relay_requests_total", requests, {{"op", "bridge"}, {"result", "refused_admission"}}),
          r.Counter("pp_circuit_relay_requests_total", requests,
                    {{"op", "bridge"}, {"result", "refused_standby_full"}}),
          r.Counter("pp_circuit_relay_requests_total", requests, {{"op", "reserve"}, {"result", "accepted"}}),
          r.Counter("pp_circuit_relay_requests_total", requests, {{"op", "reserve"}, {"result", "refused"}}),
          r.Counter("pp_circuit_relay_tunnels_total", tunnels, {{"result", "bridged"}}),
          r.Counter("pp_circuit_relay_tunnels_total", tunnels, {{"result", "failed"}}),
          r.Histogram("pp_circuit_relay_setup_seconds", "Circuit relay request to bridged.",
                      {0.05, 0.1, 0.25, 0.5, 1, 2.5, 5, 10}),
      };
      const char* failures = "Admitted circuit relay bridges that failed, by the refusal the dialer heard.";
      for (size_t i = 0; i < kCircuitRefusalReasons.size(); ++i) {
        const char* wire = CircuitRefusalWire(kCircuitRefusalReasons[i]);
        m.bridge_failures[i] =
            &r.Counter("pp_circuit_relay_bridge_failures_total", failures, {{"reason", *wire ? wire : "generic"}});
      }
      return m;
    }
  }
};

} // namespace

struct CircuitRelayServer::Impl {
  explicit Impl(MetricsRegistry& registry) : metrics(CircuitRelayMetrics::In(registry)) {}

  pp::amp::AmpRuntime* runtime = nullptr;
  /** This mesh's operator metrics (its MeshHost's registry). */
  CircuitRelayMetrics metrics;
  std::mutex mu;
  CircuitRelayAdmissionPolicy admission;
  /** Whether this node is unreachable from outside now (SetUnreachable); under `mu`. */
  std::function<bool()> unreachable;
  /** The node's service levels (MeshHost's); null: none said. */
  std::atomic<ServiceLoadMonitor*> load{nullptr};
  std::atomic<bool> started{false};
  std::atomic<bool> stopped{true};
  std::atomic<bool> serve_inbound{true};
  std::atomic<uint64_t> next_id{1};
  pp::amp::AmpRuntime::IoTickId io_tick_id = 0;
  pp::amp::PeerConnectedListenerId peer_connected_listener_id_ = 0;
  /** PostIo(raw Impl*) — Invalidate on AbortInflight (Stop calls Abort). */
  pp::Lifetime deferred;
  /** IoTick / PeerConnected / protocol handler — Invalidate only on Stop (survives mid-life Abort). */
  pp::Lifetime lifetime;

  /** One served bridge: dialer ↔ this relay (near) spliced to this relay ↔ target (far). */
  struct Tunnel {
    CircuitTunnelId id;
    CircuitTunnelPhase phase = CircuitTunnelPhase::Idle;
    Clock::time_point deadline{};
    /** Request received (setup latency); set once bridged. */
    Clock::time_point created = Clock::now();
    bool bridged = false;
    CircuitBridgeTarget target;
    std::string dialer_peer_id;
    std::string resolved_multiaddr;
    std::shared_ptr<pp::amp::ChannelSession> near_session; // dialer↔relay circuit channel
    std::shared_ptr<pp::amp::ChannelSession> far_session;  // relay↔target protocol channel
    std::shared_ptr<pp::amp::ChannelBridge> bridge;
    bool finished = false;
    bool local_cancel = false;
    /** Absolute steady ms; 0 = not waiting for a far link (event-driven ServeDial). */
    int64_t serve_far_wait_deadline_ms = 0;
    /** The target's dial key once resolved (NormalizeAmpCircuitTarget). */
    std::string target_key;
    /** Dial key this tunnel registered for its target (forgotten in TearDown); empty = none. */
    std::string registered_target_key;
  };

  struct Reservation {
    std::shared_ptr<pp::amp::ChannelSession> session;
    Clock::time_point deadline{};
  };

  std::unordered_map<uint64_t, std::unique_ptr<Tunnel>> tunnels;
  /** Bytes spliced by bridges already torn down (under `mu`). */
  uint64_t closed_bridge_bytes = 0;
  size_t max_standby = kCircuitDefaultMaxStandby;
  size_t max_standby_per_dialer = kCircuitDefaultMaxStandbyPerDialer;
  /** Parked answerers and live bridges at most (the operator's capacity; under `mu`). */
  size_t max_reservations = kCircuitMaxReservations;
  size_t max_tunnels = kCircuitMaxTunnels;
  /** PeerId → parked inbound circuit channel from an answerer (op=reserve). */
  std::unordered_map<std::string, Reservation> reservations;
  /** Dialer PeerId → when it last had this relay dial new target addresses, this minute. */
  struct TargetWindow {
    Clock::time_point start{};
    size_t count = 0;
  };
  std::unordered_map<std::string, TargetWindow> new_targets_by_dialer;
  /** PeerId → ServeDial tunnels waiting for Connected / reserve (H010 event wait). */
  std::unordered_map<std::string, std::vector<CircuitTunnelId>> far_leg_waiters_;

  /** Live bridges, relay-wide and from `dialer`. Under `mu`. */
  /**
   * Requires `mu`. The park and relay pressures this server sees (reservations
   * held, bridges live, of their limits), then the level for `service`.
   */
  ServiceLoad PublishLoadLocked(const MeshService service) {
    ServiceLoadMonitor* monitor = load.load(std::memory_order_acquire);
    if (!monitor) {
      return ServiceLoad::Unknown;
    }
    monitor->SetPressure(MeshService::Park, "reservations",
                         static_cast<double>(reservations.size()) / static_cast<double>(max_reservations));
    monitor->SetPressure(MeshService::Relay, "bridges",
                         static_cast<double>(CountLiveTunnelsLocked({}).first) / static_cast<double>(max_tunnels));
    return monitor->Level(service);
  }

  std::pair<size_t, size_t> CountLiveTunnelsLocked(const std::string& dialer) const {
    size_t total = 0;
    size_t from_dialer = 0;
    for (const auto& [_, tunnel] : tunnels) {
      if (!tunnel || tunnel->finished) {
        continue;
      }
      ++total;
      if (tunnel->dialer_peer_id == dialer) {
        ++from_dialer;
      }
    }
    return {total, from_dialer};
  }

  /** One more new target address from `dialer` this minute, or false when it had its share. */
  bool TakeNewTargetLocked(const std::string& dialer) {
    const auto now = Clock::now();
    if (new_targets_by_dialer.size() > max_tunnels) {
      std::erase_if(new_targets_by_dialer,
                    [&](const auto& entry) { return now - entry.second.start >= std::chrono::minutes(1); });
    }
    TargetWindow& window = new_targets_by_dialer[dialer];
    if (now - window.start >= std::chrono::minutes(1)) {
      window = TargetWindow{now, 0};
    }
    if (window.count >= kCircuitMaxNewTargetsPerDialerPerMinute) {
      return false;
    }
    ++window.count;
    return true;
  }

  /** Live standby circuits this relay serves, relay-wide and from `dialer`. Under `mu`. */
  void CountStandbyLocked(const std::string& dialer, CircuitAdmitContext& admit) const {
    admit.max_standby = max_standby;
    admit.max_standby_per_dialer = max_standby_per_dialer;
    for (const auto& [_, tunnel] : tunnels) {
      if (!tunnel || tunnel->finished || tunnel->target.standby_priority == CircuitStandbyPriority::None) {
        continue;
      }
      ++admit.standby_total;
      if (tunnel->dialer_peer_id == dialer) {
        ++admit.standby_from_dialer;
      }
    }
  }

  void PostIo(std::function<void()> task) {
    if (!runtime || !task) {
      return;
    }
    // Exclusive deferred-self post: Invalidate on Abort/Stop makes queued raw-this work no-op.
    deferred.Post([rt = runtime](std::function<void()> t) { rt->PostToIo(std::move(t)); }, std::move(task));
  }

  Tunnel* Find(const CircuitTunnelId id) {
    auto it = tunnels.find(id.value);
    return it == tunnels.end() ? nullptr : it->second.get();
  }

  void ClearFarLegWait(Tunnel& tunnel) {
    tunnel.serve_far_wait_deadline_ms = 0;
    const std::string& peer_id = tunnel.target.target_peer_id;
    if (peer_id.empty()) {
      return;
    }
    auto it = far_leg_waiters_.find(peer_id);
    if (it == far_leg_waiters_.end()) {
      return;
    }
    auto& ids = it->second;
    ids.erase(
        std::remove_if(ids.begin(), ids.end(), [&](const CircuitTunnelId id) { return id.value == tunnel.id.value; }),
        ids.end());
    if (ids.empty()) {
      far_leg_waiters_.erase(it);
    }
  }

  void ArmFarLegWait(Tunnel& tunnel) {
    const int64_t tunnel_deadline_ms = tunnel.deadline.time_since_epoch().count() == 0 ? 0 : SteadyMs(tunnel.deadline);
    tunnel.serve_far_wait_deadline_ms =
        CircuitServeDialArmFarLegWaitDeadlineMs(SteadyMs(Clock::now()), tunnel_deadline_ms);
    tunnel.phase = CircuitTunnelPhase::ServeDial;
    const std::string& peer_id = tunnel.target.target_peer_id;
    if (peer_id.empty()) {
      return;
    }
    auto& ids = far_leg_waiters_[peer_id];
    for (const auto id : ids) {
      if (id.value == tunnel.id.value) {
        return;
      }
    }
    ids.push_back(tunnel.id);
  }

  /** PeerConnected / reserve event — resume ServeDial waiters for this PeerId. */
  void NotifyFarLegReady(const std::string& peer_id) {
    if (peer_id.empty() || !runtime) {
      return;
    }
    std::vector<CircuitTunnelId> ids;
    {
      std::lock_guard lock(mu);
      auto it = far_leg_waiters_.find(peer_id);
      if (it == far_leg_waiters_.end()) {
        return;
      }
      ids = it->second;
    }
    for (const auto id : ids) {
      PostIo([this, id]() {
        Tunnel* tunnel = nullptr;
        {
          std::lock_guard lock(mu);
          tunnel = Find(id);
          if (!tunnel || tunnel->finished || tunnel->phase != CircuitTunnelPhase::ServeDial ||
              tunnel->serve_far_wait_deadline_ms == 0) {
            return;
          }
        }
        BeginServe(*tunnel);
      });
    }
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
   * The Connected link a lookup by PeerId picks: the peer's ADP link, else its carrier-backed one (at most one of
   * each, A024). None when the peer has no Connected link.
   */
  std::optional<pp::amp::LinkSnapshotEx> ConnectedLinkOfPeer(const std::string& peer_id) const {
    std::optional<pp::amp::LinkSnapshotEx> carrier;
    for (auto& link : runtime->LinksOfPeer(peer_id)) {
      if (link.transport == pp::amp::TransportClass::Adp) {
        return std::move(link);
      }
      if (!carrier) {
        carrier = std::move(link);
      }
    }
    return carrier;
  }

  /**
   * A tunnel whose peer's link went: tear it down.
   * Do not treat HasLink(key)==false alone as lost: ADP links are often under inbound:…
   * or dial aliases while the tunnel key is PeerId ([A024] / dogfood dual-NAT). Grace while a
   * dialable endpoint remains during ServeDial.
   */
  bool PeerLinkMissing(const Tunnel& tunnel) const {
    if (!runtime) {
      return false;
    }
    auto adp_gone = [this](const std::string& peer_id) {
      if (peer_id.empty()) {
        return false;
      }
      if (!runtime->LinksOfPeer(peer_id).empty()) {
        return false;
      }
      return !HasLink(peer_id);
    };
    auto dialing_grace = [this](const CircuitTunnelPhase phase, const std::string& peer_id) {
      if (peer_id.empty() || phase != CircuitTunnelPhase::ServeDial) {
        return false;
      }
      return runtime->GetLinkSnapshot(peer_id).has_endpoint;
    };
    if (tunnel.near_session && adp_gone(tunnel.dialer_peer_id) && !dialing_grace(tunnel.phase, tunnel.dialer_peer_id)) {
      return true;
    }
    if (tunnel.far_session && !tunnel.target.target_peer_id.empty() && adp_gone(tunnel.target.target_peer_id) &&
        !dialing_grace(tunnel.phase, tunnel.target.target_peer_id)) {
      return true;
    }
    return false;
  }

  /** Requires `mu`. The dialer hears why (never an opaque timeout), then the tunnel goes. */
  void FailNear(Tunnel& tunnel, const CircuitRefusal refusal, const std::string& message) {
    if (!tunnel.finished && !tunnel.bridged) {
      metrics.BridgeFailure(refusal).Inc();
    }
    if (tunnel.near_session) {
      tunnel.near_session->Send(ErrorBody(refusal, message));
    }
    TearDown(tunnel, false, message);
  }

  /** Requires `mu`. */
  /** Requires `mu`. Another tunnel still dials / uses this target's dial key. */
  bool AnyTunnelTargets(const std::string& target_key) const {
    for (const auto& [_, other] : tunnels) {
      if (other && other->target_key == target_key) {
        return true;
      }
    }
    return false;
  }

  void TearDown(Tunnel& tunnel, const bool local_cancel, const std::string& /*error*/) {
    if (!tunnel.finished && !tunnel.bridged) {
      metrics.tunnels_failed.Inc();
    }
    ClearFarLegWait(tunnel);
    tunnel.local_cancel = local_cancel || tunnel.local_cancel;
    tunnel.phase = CircuitTunnelPhase::Closing;
    tunnel.finished = true;
    if (tunnel.bridge) {
      auto bridge = std::move(tunnel.bridge);
      closed_bridge_bytes += bridge->ForwardedBytes();
      bridge->Stop();
    }
    if (tunnel.near_session) {
      CloseQuietSlot(tunnel.near_session);
    }
    if (tunnel.far_session) {
      CloseQuietSlot(tunnel.far_session);
    }
    const std::string registered_key = std::move(tunnel.registered_target_key);
    tunnels.erase(tunnel.id.value);
    if (!registered_key.empty() && runtime && !AnyTunnelTargets(registered_key)) {
      runtime->UnregisterEndpoint(registered_key);
    }
  }

  /**
   * Io tick: tunnels whose link went (a poll, run soon after link drops), far-leg waits and deadlines that passed,
   * reservations that expired or closed. Returns how soon the next of those deadlines is (kIoTickIdle: none).
   */
  std::chrono::milliseconds TickDeadlines() {
    const auto now = Clock::now();
    const int64_t now_ms = SteadyMs(now);
    auto next = Clock::time_point::max();
    std::vector<CircuitTunnelId> timed_out;
    std::vector<CircuitTunnelId> link_lost;
    std::vector<CircuitTunnelId> far_wait_expired;
    std::vector<std::string> expired_reserves;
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
        // Deadline event for event-driven ServeDial far-leg wait (not a poll-resume).
        if (tunnel->phase == CircuitTunnelPhase::ServeDial && tunnel->serve_far_wait_deadline_ms != 0) {
          if (now_ms >= tunnel->serve_far_wait_deadline_ms) {
            far_wait_expired.push_back(tunnel->id);
            continue;
          }
          next = std::min(next, now + std::chrono::milliseconds(tunnel->serve_far_wait_deadline_ms - now_ms));
        }
        if (tunnel->deadline.time_since_epoch().count() == 0) {
          continue;
        }
        if (CircuitTunnelPhaseIsActive(tunnel->phase) && tunnel->phase != CircuitTunnelPhase::Bridging) {
          if (now >= tunnel->deadline) {
            timed_out.push_back(tunnel->id);
          } else {
            next = std::min(next, tunnel->deadline);
          }
        }
      }
      for (auto& [peer_id, res] : reservations) {
        if (now >= res.deadline || !res.session || res.session->IsClosed()) {
          expired_reserves.push_back(peer_id);
        } else {
          next = std::min(next, res.deadline);
        }
      }
    }
    for (const auto id : link_lost) {
      std::lock_guard lock(mu);
      if (auto* tunnel = Find(id); tunnel && tunnel->phase != CircuitTunnelPhase::Closing) {
        TearDown(*tunnel, false, "circuit-relay peer link lost");
      }
    }
    for (const auto id : far_wait_expired) {
      std::lock_guard lock(mu);
      if (auto* tunnel = Find(id); tunnel && !tunnel->finished && tunnel->phase == CircuitTunnelPhase::ServeDial) {
        FailNear(*tunnel, CircuitRefusal::TargetNotReserved, std::string(kCircuitTargetPeerNotRegistered));
      }
    }
    for (const auto id : timed_out) {
      std::lock_guard lock(mu);
      if (auto* tunnel = Find(id)) {
        // ServeDial must always fail_near before TearDown — otherwise dialer WaitAck expires as
        // opaque `bridge timed out` (dogfooding) and H010 sticky cannot classify the miss.
        const bool serve_dial = tunnel->phase == CircuitTunnelPhase::ServeDial;
        const bool far_wait = serve_dial && tunnel->serve_far_wait_deadline_ms != 0;
        const bool peer_id_only = tunnel->target.target_multiaddr.empty() && !tunnel->target.target_peer_id.empty();
        const bool not_reserved = far_wait || (serve_dial && peer_id_only);
        const std::string err_msg =
            not_reserved ? std::string(kCircuitTargetPeerNotRegistered)
                         : (serve_dial ? "relay target stream timed out" : "circuit-relay bridge timed out");
        if (serve_dial) {
          FailNear(*tunnel, not_reserved ? CircuitRefusal::TargetNotReserved : CircuitRefusal::TargetUnreachable,
                   err_msg);
        } else {
          TearDown(*tunnel, false, err_msg);
        }
      }
    }
    for (const auto& peer_id : expired_reserves) {
      std::lock_guard lock(mu);
      auto it = reservations.find(peer_id);
      if (it == reservations.end()) {
        continue;
      }
      CloseQuietSlot(it->second.session);
      reservations.erase(it);
    }
    // Also between requests: other services' replies say these levels ("loads"), and a level only a request moved
    // would stay full after the parks ended, with no one asking again.
    std::lock_guard lock(mu);
    (void)PublishLoadLocked(MeshService::Park);
    return next == Clock::time_point::max() ? pp::amp::AmpRuntime::kIoTickIdle
                                            : std::chrono::ceil<std::chrono::milliseconds>(next - now);
  }

  void ArmBridge(Tunnel& tunnel) {
    if (!tunnel.near_session || !tunnel.far_session) {
      TearDown(tunnel, false, "circuit-relay bridge missing sessions");
      return;
    }
    tunnel.phase = CircuitTunnelPhase::Bridging;
    tunnel.bridged = true;
    metrics.tunnels_bridged.Inc();
    metrics.setup_seconds.Observe(std::chrono::duration<double>(Clock::now() - tunnel.created).count());
    tunnel.bridge = std::make_shared<pp::amp::ChannelBridge>();
    const CircuitTunnelId id = tunnel.id;
    // Relayed for two others: each leg's bytes in that leg's class, after this node's own (TC008).
    tunnel.bridge->Attach(
        tunnel.near_session, tunnel.far_session, {},
        [this, id]() {
          PostIo([this, id]() {
            std::lock_guard lock(mu);
            if (auto* tunnel = Find(id)) {
              const auto decision = DecideCircuitTunnelClose(CircuitTunnelCloseContext{
                  .phase = tunnel->phase,
                  .local_cancel = tunnel->local_cancel,
                  .remote_terminal = true,
                  .finished = tunnel->finished,
              });
              if (decision == CircuitTunnelCloseDecision::Ignore) {
                return;
              }
              TearDown(*tunnel, tunnel->local_cancel, "circuit-relay tunnel closed");
            }
          });
        },
        pp::amp::TrafficOrigin::Forwarded);
  }

  void ContinueServeAfterTargetOpen(Tunnel& tunnel, const pp::amp::LinkHandle target_link, const uint32_t channel_id) {
    tunnel.far_session =
        runtime->BindChannel(target_link, channel_id, CircuitTargetChannelPolicy(tunnel.target.target_protocol),
                             [](Roe<std::vector<uint8_t>>) { return true; });
    if (!tunnel.far_session) {
      TearDown(tunnel, false, "relay target stream timed out"); // the target's link went (or is not connected)
      return;
    }
    if (const auto cls = CircuitCarrierTierClass(tunnel.target.carrier_tier)) {
      (void)tunnel.far_session->SetTrafficClass(*cls);
    }

    common::Object response;
    response.set("v", int64_t{kCircuitWireVersion});
    response.set("ok", true);
    response.set("resolved_multiaddr", tunnel.resolved_multiaddr);
    if (tunnel.target.target_protocol == pp::amp::kAmpCircuitCarrierProtocolId) {
      response.set("tiers", true); // this relay forwards a nested link's carriers by tier (pp-cpp-mesh v13.1)
    }
    if (ServiceLoadMonitor* monitor = load.load(std::memory_order_acquire)) {
      SetLoadFields(response, monitor->Level(MeshService::Relay), monitor);
    }
    // Answered: from here the link to the dialer keeps the tier of what the bridge carries.
    (void)tunnel.near_session->SetKeepaliveTier(pp::amp::KeepaliveTier::None);
    if (!tunnel.near_session->Send(JsonToBody(common::DumpJson(response)))) {
      TearDown(tunnel, false, "failed to ack bridge");
      return;
    }
    ArmBridge(tunnel);
  }

  /** Far leg channel requested on `dial_key`: wait for it to open, then splice. */
  void OnFarChannel(const CircuitTunnelId id, const std::string& dial_key, const Clock::time_point deadline,
                    pp::amp::ChannelRoe channel) {
    uint32_t channel_id = 0;
    {
      std::lock_guard lock(mu);
      auto* tunnel = Find(id);
      if (!tunnel) {
        return;
      }
      if (!channel) {
        FailNear(*tunnel, CircuitRefusal::TargetUnreachable, channel.error().message);
        return;
      }
      if (!HasLink(dial_key)) {
        TearDown(*tunnel, false, "relay target stream timed out");
        return;
      }
      channel_id = *channel;
    }
    ScheduleWhenChannelOpen(dial_key, channel_id, deadline, [this, id, dial_key, channel_id](const bool open) {
      std::lock_guard lock(mu);
      auto* tunnel = Find(id);
      if (!tunnel) {
        return;
      }
      if (!open) {
        FailNear(*tunnel, CircuitRefusal::TargetUnreachable, "relay target stream timed out");
        return;
      }
      const pp::amp::LinkHandle link = runtime->SnapshotByDialKey(dial_key).handle;
      if (!link.valid()) {
        TearDown(*tunnel, false, "relay target stream timed out");
        return;
      }
      ContinueServeAfterTargetOpen(*tunnel, link, channel_id);
    });
  }

  CircuitAdmitDecision AdmitBridge(const Tunnel& tunnel) {
    CircuitAdmitContext admit;
    admit.service_started = started.load(std::memory_order_acquire) && serve_inbound.load(std::memory_order_acquire);
    admit.stopping = stopped.load(std::memory_order_acquire);
    admit.dialer_peer_id = tunnel.dialer_peer_id;
    admit.op = "bridge";
    {
      std::lock_guard lock(mu);
      admit.serve_scope_mask = admission.serve_scope_mask;
      admit.contact_peer_ids = admission.contact_peer_ids;
      admit.strangers = admission.strangers;
      admit.unreachable = unreachable && unreachable();
    }
    return DecideCircuitAdmit(admit);
  }

  /**
   * Peer-id-only target without a live far leg: wait for PeerConnected / reserve (H010), not a
   * Tick poll. Returns true when BeginServe should stop here (waiting or failed).
   */
  bool WaitForFarLeg(Tunnel& tunnel) {
    const size_t connected = runtime->LinksOfPeer(tunnel.target.target_peer_id).size();
    if (CircuitPeerIdOnlyHasLiveFarLeg(connected)) {
      ClearFarLegWait(tunnel);
      return false;
    }
    if (tunnel.serve_far_wait_deadline_ms != 0 && SteadyMs(Clock::now()) >= tunnel.serve_far_wait_deadline_ms) {
      FailNear(tunnel, CircuitRefusal::TargetNotReserved, std::string(kCircuitTargetPeerNotRegistered));
      return true;
    }
    ArmFarLegWait(tunnel);
    // Lost-wakeup: PeerConnected / reserve may land between CountConnected and arm.
    if (!CircuitPeerIdOnlyHasLiveFarLeg(runtime->LinksOfPeer(tunnel.target.target_peer_id).size())) {
      return true;
    }
    ClearFarLegWait(tunnel);
    return false;
  }

  void BeginServe(Tunnel& tunnel) {
    tunnel.phase = CircuitTunnelPhase::ServeDial;
    const auto decision = AdmitBridge(tunnel);
    if (decision == CircuitAdmitDecision::RefuseStranger) {
      FailNear(tunnel, CircuitRefusal::Refused, "relay scope: stranger refused");
      return;
    }
    if (decision != CircuitAdmitDecision::Allow) {
      if (decision == CircuitAdmitDecision::RefuseBadOp) {
        FailNear(tunnel, CircuitRefusal::BadRequest, "unsupported op");
      } else {
        FailNear(tunnel, CircuitRefusal::NotReady, "circuit-relay service not ready");
      }
      return;
    }

    // Live op=reserve → peer-id-only Connected path (H010 CircuitServeDialPolicy).
    bool reservation_hit = false;
    {
      std::lock_guard lock(mu);
      const std::string& tid = tunnel.target.target_peer_id;
      if (!tid.empty()) {
        auto it = reservations.find(tid);
        const bool live_res = it != reservations.end() && it->second.session && !it->second.session->IsClosed();
        reservation_hit = live_res;
        if (CircuitServeDialClearTargetMaWhenReserved(live_res, !tunnel.target.target_multiaddr.empty())) {
          tunnel.target.target_multiaddr.clear();
        }
      }
    }

    const bool peer_id_only = tunnel.target.target_multiaddr.empty() && !tunnel.target.target_peer_id.empty();
    const size_t connected_for_target = peer_id_only ? runtime->LinksOfPeer(tunnel.target.target_peer_id).size() : 0;
    CircuitTunnelLog().info << "circuit ServeDial dialer=" << logging::LogId(tunnel.dialer_peer_id)
                            << " serve_target=" << logging::LogId(tunnel.target.target_peer_id)
                            << " peer_id_only=" << (peer_id_only ? 1 : 0)
                            << " reservation_hit=" << (reservation_hit ? 1 : 0)
                            << " connected_for_target=" << connected_for_target; // log-text: peer_id_only is a flag
    if (peer_id_only && WaitForFarLeg(tunnel)) {
      return;
    }

    auto normalized = NormalizeAmpCircuitTarget(*runtime, tunnel.target, tunnel.registered_target_key);
    if (!normalized) {
      FailNear(tunnel, normalized.error().GetCode(), normalized.error().message);
      return;
    }
    tunnel.resolved_multiaddr = normalized->second;
    tunnel.target_key = normalized->first;
    const std::string target_key = normalized->first;
    const CircuitTunnelId id = tunnel.id;
    const auto deadline = tunnel.deadline;
    const std::string target_protocol = tunnel.target.target_protocol;

    // Peer-id-only → OpenChannel on the live far leg's link (H010); never EnsureAssociation→Preferred.
    if (CircuitServeDialOpenOnLiveLink(normalized->second.empty())) {
      const auto live = ConnectedLinkOfPeer(target_key);
      if (!live) {
        FailNear(tunnel, CircuitRefusal::TargetNotReserved, std::string(kCircuitTargetPeerNotRegistered));
        return;
      }
      const std::string dial_key = live->dial_key;
      runtime->OpenChannel(live->handle, target_protocol, CircuitTargetChannelPolicy(target_protocol),
                           [this, id, dial_key, deadline](pp::amp::ChannelRoe channel) {
                             OnFarChannel(id, dial_key, deadline, std::move(channel));
                           });
      return;
    }

    runtime->EnsureAssociation(target_key, [this, id, target_key, deadline, target_protocol](pp::amp::LinkRoe assoc) {
      {
        std::lock_guard lock(mu);
        auto* tunnel = Find(id);
        if (!tunnel) {
          return;
        }
        if (!assoc) {
          FailNear(*tunnel, CircuitRefusal::TargetUnreachable, assoc.error().message);
          return;
        }
      }
      runtime->OpenChannel(target_key, target_protocol, CircuitTargetChannelPolicy(target_protocol),
                           [this, id, target_key, deadline](pp::amp::ChannelRoe channel) {
                             OnFarChannel(id, target_key, deadline, std::move(channel));
                           });
    });
  }

  /** Off-IO continuation of an inbound request (op=reserve or op=bridge). */
  void HandleRequest(const std::shared_ptr<pp::amp::ChannelSession>& near_session, const std::string& remote,
                     const common::Object& root) {
    // The version first, before the op and admission: a newer request is named, not misread.
    if (auto newer = NewerWireVersion(root, "v", kCircuitWireVersion)) {
      CircuitTunnelLog().info << "circuit request refused dialer=" << logging::LogId(remote) << " v=" << *newer;
      near_session->Send(
          ErrorBody(CircuitRefusal::BadVersion, "unsupported circuit-relay version " + std::to_string(*newer)));
      near_session->Close();
      return;
    }
    const std::string op = root.getString("op").value_or("");
    CircuitAdmitContext admit;
    admit.service_started = started.load(std::memory_order_acquire) && serve_inbound.load(std::memory_order_acquire);
    admit.stopping = stopped.load(std::memory_order_acquire);
    admit.dialer_peer_id = remote;
    admit.op = op;
    admit.standby_priority = ParseCircuitStandbyPriority(root.getString("standby_priority").value_or(""));
    {
      std::lock_guard lock(mu);
      admit.serve_scope_mask = admission.serve_scope_mask;
      admit.contact_peer_ids = admission.contact_peer_ids;
      admit.strangers = admission.strangers;
      admit.unreachable = unreachable && unreachable();
      CountStandbyLocked(remote, admit);
    }
    const auto decision = DecideCircuitAdmit(admit);
    const MeshService service = op == "reserve" ? MeshService::Park : MeshService::Relay;
    ServiceLoad level = ServiceLoad::Unknown;
    {
      std::lock_guard lock(mu);
      level = PublishLoadLocked(service);
    }
    auto refuse = [&](const CircuitRefusal refusal, const std::string& message) {
      near_session->Send(ErrorBody(refusal, message, level, load.load(std::memory_order_acquire)));
      near_session->Close();
    };
    if (decision == CircuitAdmitDecision::RefuseStandbyFull) {
      metrics.bridge_refused_standby_full.Inc();
      CircuitTunnelLog().info << "circuit standby refused dialer=" << logging::LogId(remote)
                              << " priority=" << CircuitStandbyPriorityWire(admit.standby_priority)
                              << " standby=" << admit.standby_total;
      refuse(CircuitRefusal::Busy, "relay busy: standby refused");
      return;
    }
    if (decision != CircuitAdmitDecision::Allow) {
      (op == "reserve" ? metrics.reserve_refused : metrics.bridge_refused_admission).Inc();
      if (decision == CircuitAdmitDecision::RefuseStranger) {
        refuse(CircuitRefusal::Refused, "relay scope: stranger refused");
      } else if (decision == CircuitAdmitDecision::RefuseBadOp) {
        refuse(CircuitRefusal::BadRequest, "unsupported op");
      } else {
        refuse(CircuitRefusal::NotReady, "circuit-relay service not ready");
      }
      return;
    }
    if (op == "reserve") {
      HandleReserve(near_session, remote, root, refuse, level);
      return;
    }
    const std::string target_protocol = root.getString("target_protocol").value_or(kCircuitRelayProtocolId);
    if (!CircuitTargetProtocolAllowed(target_protocol)) {
      metrics.bridge_refused_admission.Inc();
      CircuitTunnelLog().warning << "circuit bridge refused dialer=" << logging::LogId(remote)
                                 << " protocol=" << target_protocol;
      refuse(CircuitRefusal::BadRequest, "circuit bridge: target protocol not relayed");
      return;
    }
    if (ServiceLoadRefusesNew(level)) {
      // Full or draining for relaying: what it says is what it does
      // (docs/PEER_REACH.md § Service load).
      metrics.bridge_refused_admission.Inc();
      CircuitTunnelLog().warning << "circuit bridge refused dialer=" << logging::LogId(remote)
                                 << " load=" << ServiceLoadWire(level);
      refuse(CircuitRefusal::Busy, std::string("relay busy: relay ") + ServiceLoadWire(level));
      return;
    }
    {
      std::lock_guard lock(mu);
      const auto [total, from_dialer] = CountLiveTunnelsLocked(remote);
      if (total >= max_tunnels || from_dialer >= kCircuitMaxTunnelsPerDialer) {
        metrics.bridge_refused_admission.Inc();
        CircuitTunnelLog().warning << "circuit bridge refused dialer=" << logging::LogId(remote) << " tunnels=" << total
                                   << " from_dialer=" << from_dialer;
        refuse(CircuitRefusal::Busy, "relay busy: too many bridges");
        return;
      }
      if (!root.getString("target_multiaddr").value_or("").empty() && !TakeNewTargetLocked(remote)) {
        metrics.bridge_refused_admission.Inc();
        CircuitTunnelLog().warning << "circuit bridge refused dialer=" << logging::LogId(remote)
                                   << " reason=target-rate";
        refuse(CircuitRefusal::Busy, "relay busy: too many new targets");
        return;
      }
    }
    metrics.bridge_accepted.Inc();
    CircuitTunnelId id{};
    {
      std::lock_guard lock(mu);
      auto tunnel = std::make_unique<Tunnel>();
      tunnel->id = CircuitTunnelId{next_id.fetch_add(1, std::memory_order_relaxed)};
      tunnel->dialer_peer_id = remote;
      tunnel->near_session = near_session;
      tunnel->target.target_peer_id = root.getString("target_peer_id").value_or("");
      tunnel->target.target_multiaddr = root.getString("target_multiaddr").value_or("");
      tunnel->target.target_protocol = root.getString("target_protocol").value_or("");
      tunnel->target.standby_priority = admit.standby_priority;
      if (tunnel->target.target_protocol == pp::amp::kAmpCircuitCarrierProtocolId) {
        // A nested link's carrier for a tier (TC008): forwarded as that tier; anything else is the first carrier's.
        const int64_t tier = root.getNonNegInt("tier").value_or(0);
        tunnel->target.carrier_tier = CircuitCarrierTierClass(tier) ? static_cast<uint8_t>(tier) : 0;
      }
      if (tunnel->target.target_protocol.empty()) {
        tunnel->target.target_protocol = kCircuitRelayProtocolId;
      }
      // The near leg was bound Control (Reliable, strict in-order) to read this JSON request. A
      // call-media carrier is sent best-effort by the dialer: keep Control and the first lost /
      // reordered frame makes the mux reject every later one ("out of order seq") — dialer→target
      // dead for the rest of the call (hard lab CGNAT + 1 % loss; dogfooding, 2026-09-24). Match
      // the far leg's policy.
      // Held warm until answered: the far-leg wait and a dial to the target outlast a cold link's liveness window.
      (void)near_session->SetPolicy(
          CircuitPendingRequestPolicy(CircuitTargetChannelPolicy(tunnel->target.target_protocol)));
      if (const auto cls = CircuitCarrierTierClass(tunnel->target.carrier_tier)) {
        (void)near_session->SetTrafficClass(*cls);
      }
      const int64_t timeout_ms = CircuitRequestTimeoutMs(root.getNonNegInt("timeout_ms"),
                                                         kCircuitDefaultBridgeTimeoutMs, kCircuitMaxBridgeTimeoutMs);
      tunnel->deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
      id = tunnel->id;
      tunnels[tunnel->id.value] = std::move(tunnel);
    }
    if (auto* tunnel = Find(id)) {
      BeginServe(*tunnel);
    }
  }

  template <typename Refuse>
  void HandleReserve(const std::shared_ptr<pp::amp::ChannelSession>& near_session, const std::string& remote,
                     const common::Object& root, Refuse& refuse, const ServiceLoad level) {
    if (remote.empty()) {
      metrics.reserve_refused.Inc();
      CircuitTunnelLog().warning << "circuit reserve refused: remote peer id unknown";
      refuse(CircuitRefusal::Refused, "circuit reserve: remote peer id unknown");
      return;
    }
    const int64_t timeout_ms = CircuitRequestTimeoutMs(root.getNonNegInt("timeout_ms"), kCircuitDefaultReserveTimeoutMs,
                                                       kCircuitMaxReserveTimeoutMs);
    {
      std::lock_guard lock(mu);
      // A renewal is not new work: a phone parked here stays parked while the
      // node is full or draining.
      if (!reservations.contains(remote) && ServiceLoadRefusesNew(level)) {
        metrics.reserve_refused.Inc();
        CircuitTunnelLog().warning << "circuit reserve refused key=" << logging::LogId(remote)
                                   << " load=" << ServiceLoadWire(level);
        refuse(CircuitRefusal::Busy, std::string("relay busy: park ") + ServiceLoadWire(level));
        return;
      }
      if (!reservations.contains(remote) && reservations.size() >= max_reservations) {
        metrics.reserve_refused.Inc();
        CircuitTunnelLog().warning << "circuit reserve refused: relay holds " << reservations.size();
        refuse(CircuitRefusal::Busy, "relay busy: too many reservations");
        return;
      }
      Reservation res;
      res.session = near_session;
      res.deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
      reservations[remote] = std::move(res);
    }
    metrics.reserve_accepted.Inc();
    CircuitTunnelLog().info << "circuit reserve key=" << logging::LogId(remote) << " timeout_ms=" << timeout_ms;
    common::Object ack;
    ack.set("v", int64_t{kCircuitWireVersion});
    ack.set("ok", true);
    ack.set("op", "reserve");
    // draining: the phone parks elsewhere when it can (still served here meanwhile)
    SetLoadFields(ack, level, load.load(std::memory_order_acquire));
    near_session->Send(JsonToBody(common::DumpJson(ack)));
    // Answerer park may complete after the dialer already armed a ServeDial wait.
    NotifyFarLegReady(remote);
  }

  void HandleInboundChannel(const pp::amp::LinkHandle link, const uint32_t channel_id,
                            const std::string& handler_peer_id) {
    if (stopped.load(std::memory_order_acquire) || !runtime) {
      return;
    }
    auto started_req = std::make_shared<std::atomic<bool>>(false);
    // Prefer protocol-handler PeerId (authenticated) over link.RemotePeerId() which can be
    // empty mid-handshake — empty reserve key breaks ServeDial lookup.
    std::string remote = handler_peer_id;
    if (remote.empty()) {
      // The link's snapshot (Amp v7.8): its PeerId, else its own dial key. Reached only when the runtime derives no
      // PeerId (peer_id_from_identity unset; MeshHost always sets it).
      if (const auto snap = runtime->SnapshotOf(link)) {
        remote = !snap->peer_id.empty() ? snap->peer_id : snap->dial_key;
      }
    }
    // The session's own frame handler holds it (its only owner until a tunnel or a reservation takes it).
    auto holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
    *holder = runtime->BindChannel(
        link, channel_id, pp::amp::CircuitTunnelChannelPolicy(),
        [this, holder, started_req, remote](Roe<std::vector<uint8_t>> frame) {
          const std::shared_ptr<pp::amp::ChannelSession> near_session = *holder;
          if (!frame || !near_session || stopped.load(std::memory_order_acquire)) {
            return false;
          }
          if (started_req->exchange(true, std::memory_order_acq_rel)) {
            return true; // superseded once tunnel Bind/Bridge takes over
          }
          auto root = common::TryParseObject(BodyToJson(*frame));
          if (!root) {
            near_session->Send(ErrorBody(CircuitRefusal::BadRequest, "invalid circuit-relay json"));
            return false;
          }
          PostIo([this, near_session, remote, root = *root]() { HandleRequest(near_session, remote, root); });
          return true;
        });
  }
};

CircuitRelayServer::CircuitRelayServer(pp::amp::AmpRuntime& runtime, MetricsRegistry& metrics)
    : impl_(std::make_unique<Impl>(metrics)), runtime_(runtime) {
  impl_->runtime = &runtime_;
}

CircuitRelayServer::~CircuitRelayServer() {
  Stop();
}

void CircuitRelayServer::Start() {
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
  impl_->peer_connected_listener_id_ = runtime_.AddPeerConnectedListener(
      impl_->lifetime.Bind([impl = impl_.get()](const std::string& peer_id) { impl->NotifyFarLegReady(peer_id); }));
  runtime_.SetProtocolHandler(
      kCircuitRelayProtocolId,
      impl_->lifetime.Bind(
          [impl = impl_.get()](pp::amp::LinkHandle handle, const std::string& remote_peer_id, const uint32_t ch) {
            if (!impl->runtime) {
              return;
            }
            impl->HandleInboundChannel(handle, ch, remote_peer_id);
          }));
}

void CircuitRelayServer::Stop() {
  if (!impl_->started.load(std::memory_order_acquire) && impl_->stopped.load(std::memory_order_acquire)) {
    return;
  }
  impl_->started.store(false, std::memory_order_release);
  impl_->stopped.store(true, std::memory_order_release);
  runtime_.RemoveIoTick(impl_->io_tick_id);
  impl_->io_tick_id = 0;
  if (impl_->peer_connected_listener_id_ != 0) {
    runtime_.RemovePeerConnectedListener(impl_->peer_connected_listener_id_);
    impl_->peer_connected_listener_id_ = 0;
  }
  runtime_.RemoveProtocolHandler(kCircuitRelayProtocolId);
  AbortInflight();
  impl_->lifetime.Invalidate();
}

bool CircuitRelayServer::IsStarted() const {
  return impl_->started.load(std::memory_order_acquire);
}

void CircuitRelayServer::SetAdmissionPolicy(CircuitRelayAdmissionPolicy policy) {
  std::lock_guard lock(impl_->mu);
  impl_->admission = std::move(policy);
}

void CircuitRelayServer::SetUnreachable(std::function<bool()> unreachable) {
  std::lock_guard lock(impl_->mu);
  impl_->unreachable = std::move(unreachable);
}

void CircuitRelayServer::SetLoadMonitor(ServiceLoadMonitor* monitor) {
  impl_->load.store(monitor, std::memory_order_release);
}

void CircuitRelayServer::SetServeInbound(const bool serve) {
  impl_->serve_inbound.store(serve, std::memory_order_release);
}

bool CircuitRelayServer::ServeInbound() const {
  return impl_->serve_inbound.load(std::memory_order_acquire);
}

CircuitRelayRuntimeStats CircuitRelayServer::RuntimeStats() const {
  CircuitRelayRuntimeStats stats;
  std::lock_guard lock(impl_->mu);
  for (const auto& [id, tunnel] : impl_->tunnels) {
    if (!tunnel || tunnel->finished) {
      continue;
    }
    if (tunnel->bridge) {
      stats.bytes_relayed += tunnel->bridge->ForwardedBytes();
    }
    if (tunnel->phase == CircuitTunnelPhase::Bridging) {
      ++stats.active_bridges;
    } else {
      ++stats.pending_tunnels;
    }
  }
  stats.reservations = impl_->reservations.size();
  stats.bytes_relayed += impl_->closed_bridge_bytes;
  return stats;
}

void CircuitRelayServer::SetStandbyLimits(const size_t max_standby, const size_t max_per_dialer) {
  std::lock_guard lock(impl_->mu);
  if (max_standby > 0) {
    impl_->max_standby = max_standby;
  }
  if (max_per_dialer > 0) {
    impl_->max_standby_per_dialer = max_per_dialer;
  }
}

void CircuitRelayServer::SetCapacity(const size_t max_reservations, const size_t max_tunnels) {
  std::lock_guard lock(impl_->mu);
  if (max_reservations > 0) {
    impl_->max_reservations = max_reservations;
  }
  if (max_tunnels > 0) {
    impl_->max_tunnels = max_tunnels;
  }
}

void CircuitRelayServer::AbortInflight() {
  pp::amp::IoLaneMutex::SetupScope teardown; // Leave / shutdown: may wait off the lane (#816)
  // Strand before mu (IO callbacks hold the strand); off-IO callers (quit / Leave) take the strand
  // first — mu → strand deadlocked against MeshPump's TickDeadlines (strand → mu), 2026-09-25.
  runtime_.WithIoLock([this]() {
    std::lock_guard lock(impl_->mu);
    std::vector<uint64_t> ids;
    for (auto& [id, _] : impl_->tunnels) {
      ids.push_back(id);
    }
    for (const auto id : ids) {
      if (auto* tunnel = impl_->Find(CircuitTunnelId{id})) {
        impl_->TearDown(*tunnel, true, "circuit-relay aborted");
      }
    }
    for (auto& [peer_id, res] : impl_->reservations) {
      CloseQuietSlot(res.session);
    }
    impl_->reservations.clear();
  });
  // Poison already-queued PostIo(self) work; new posts after this capture a fresh snap.
  impl_->deferred.Invalidate();
}

} // namespace pp::mesh
