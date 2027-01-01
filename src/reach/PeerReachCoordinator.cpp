#include "mesh/reach/PeerReachCoordinator.h"

#include "mesh/l4/circuit/CircuitServeDialPolicy.h"
#include "common/Utilities.h"
#include "mesh/types/MeshHopDial.h"
#include "common/LogText.h"
#include "mesh/shared/LogKey.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <utility>
namespace pp::mesh {
namespace {

/** Direct-dial (EnsureAssociation) budget before circuit / punch pivot. */
constexpr int64_t kDialBudgetMs = 12000;
/**
 * AmpCircuitHopReach envelope (H010 / kCircuitReachEnvelopeMs) + nest settle slack. Once a
 * circuit Ensure has started, the reach deadline is at least this far from circuit start.
 */
constexpr int64_t kCircuitEnsureBudgetMs = 16000;
/**
 * Extra wait so the peer's own simultaneous dial can land before we give up. Await mode holds this window open after
 * its punch; the hard watchdog covers it for both modes.
 */
constexpr int64_t kPeerDialOverlapMs = 15000;
constexpr int kPollMs = 250;
/** Backoff between EnsureAssociation attempts within the dial budget. */
constexpr int kAssocRedialBackoffMs = 1500;
/**
 * Await bootstrap seed Connected before circuit / punch (H010). Must cover a full Amp hop dial
 * (~8 s) — 4 s parked=0 while the hop dial was still in flight (dogfooding).
 */
constexpr int kSeedParkAwaitMs = 12000;
/**
 * The dial to a peer on our LAN before the seed park: a LAN handshake takes milliseconds, so one
 * that has not landed by then is not on our LAN (two homes on the same 192.168.1.0/24) — abandon it
 * and park as before.
 */
constexpr int kLanDialMs = 1500;

using Lane = std::shared_ptr<pp::SerialExecutor>;

/**
 * A step on the reach's lane (the mesh's io lane; docs/THREADING.md). Steps capture the
 * lane they were started on: when the lane changes (mesh stop) every attempt was failed already,
 * so a late step on the old one finds its attempt settled.
 */
void PostOn(const Lane& lane, std::function<void()> step) {
  if (lane) {
    lane->Post(std::move(step));
  }
}

/** The circuit hints a reach request carries (its port's relays first, the lookup's helper last in its band). */
CircuitReachHints CircuitHintsOf(const PeerReachRequest& req) {
  return CircuitReachHints{req.advertised_relays, req.relay_last_in_band, req.role};
}

void ScheduleOn(const Lane& lane, const std::chrono::milliseconds delay, std::function<void()> step) {
  if (lane) {
    (void)lane->PostAfter(delay, std::move(step));
  }
}

using Err = PeerReachCoordinator::Err;
using Failure = PeerReachCoordinator::Failure;

Failure Cancelled() {
  return Failure::Of(Err::Cancelled, "peer reach cancelled");
}

Failure NoDialRegistry() {
  return Failure::Of(Err::Unavailable, "dial registry not available");
}

} // namespace

PeerReachCoordinator::Failure PeerReachCoordinator::WrapLinkFailure(const DialFailure& link) {
  using LinkErr = DialErr;
  Err code = Err::Generic;
  switch (link.GetCode()) {
    case LinkErr::EndpointNotRegistered:
      code = Err::NoEndpoint;
      break;
    case LinkErr::DialInBackoff:
      code = Err::DialInBackoff;
      break;
    case LinkErr::TooManyConcurrentDials:
    case LinkErr::MaxLinksReached:
      code = Err::DialBusy;
      break;
    case LinkErr::DialTimeout:
      code = Err::NoAnswer;
      break;
    case LinkErr::HandshakeFailed:
      code = Err::Refused;
      break;
    case LinkErr::TransportFailed:
      code = Err::TransportFailed;
      break;
    case LinkErr::VersionMismatch:
      code = Err::VersionMismatch;
      break;
    case LinkErr::OutsideAudience:
      code = Err::OutsideAudience;
      break;
    case LinkErr::Ok:
    case LinkErr::AssociationNotReady:
    case LinkErr::LinkNotFound:
    case LinkErr::NestedCarrierIncomplete:
    case LinkErr::DualDialLost:
    case LinkErr::ChannelOpenFailed:
    case LinkErr::Generic:
      code = Err::Generic;
      break;
  }
  return Failure::Of(code, detail::AppendFrom("peer reach: dial failed", "link", link.message));
}

PeerReachCoordinator::Failure PeerReachCoordinator::WrapCircuitFailure(const CircuitReachFailure& circuit) {
  const Err code = circuit.GetCode() == CircuitReachErr::Aborted ? Err::Cancelled : Err::CircuitFailed;
  return Failure::Of(code, detail::AppendFrom("peer reach: circuit failed", "circuit", circuit.message));
}

const char* PeerLinkKindName(const PeerLinkKind kind) {
  switch (kind) {
    case PeerLinkKind::Unknown:
      return "unknown";
    case PeerLinkKind::Direct:
      return "direct";
    case PeerLinkKind::Punched:
      return "punched";
    case PeerLinkKind::Relayed:
      return "relayed";
  }
  return "?";
}

/** One Ensure. Fields below `settled` are Connectivity-owner only. */
struct PeerReachCoordinator::Attempt {
  PeerReachId id = 0;
  PeerReachRequest req;
  DoneSeeing on_done;
  SeedParkAwait seed_park;
  int64_t dial_budget_ms = kDialBudgetMs;
  std::atomic<bool> settled{false};

  const std::string& Primary() const { return req.keys.front(); }
  bool IsAwait() const { return req.mode == PeerReachMode::Await; }

  int64_t started_ms = 0;
  int64_t deadline_ms = 0;
  Failure last_error = Failure::Of(Err::NotConnected, "peer not connected");
  bool circuit_started = false;
  bool circuit_inflight = false;
  bool assoc_started = false;
  bool assoc_done = false;
  int assoc_attempts = 0;
  /** A dial was due and found no key of the peer's in the dial book (DialsSeen::none_booked). */
  bool dial_unbooked = false;
  /** A dial of the reach went out: answered other than DialErr::EndpointNotRegistered, or left unanswered. */
  bool dial_went_out = false;
  /** The direct dial (EnsureAssociation) is out, not answered yet. */
  bool assoc_inflight = false;
  bool seed_park_preassoc_done = false;
  bool seed_park_ok = false;
  /**
   * A seed park is running (before the private dial, or before the circuit): nothing of ours touches
   * the peer's link meanwhile, so the peer connecting (its dial landing inbound) still settles the
   * reach — the park can take its whole timeout when the seed is gone.
   */
  bool seed_park_inflight = false;
  /** The brief same-LAN dial before the park: tried (once), and still out. */
  bool lan_dial_done = false;
  bool lan_dial_inflight = false;
  /** A step that may punch was kicked (a direct link found afterwards reads Punched). */
  bool punch_kicked = false;
  /** race_circuit: the circuit was started beside the dial; then its punch, once the dial was done. */
  bool raced = false;
  bool race_punch_started = false;
  /** A dial's miss was a version mismatch: the peer would answer a redial the same. */
  bool dial_version_mismatch = false;
  /**
   * The peer is outside the host's direct-connections audience (IDialRegistry::AllowsDirect): nothing direct starts
   * (no dial, no LAN dial, no punch); the circuit is the way. A link that is already up still settles the reach.
   */
  bool relay_only = false;
};

PeerReachCoordinator::PeerReachCoordinator(PeerReachPorts ports)
    : dial_(ports.dial),
      circuit_(ports.circuit),
      lane_(std::move(ports.lane)),
      local_listen_addrs_(std::move(ports.local_listen_addrs)),
      now_ms_(std::move(ports.now_ms)),
      dial_budget_ms_(kDialBudgetMs),
      alive_(std::make_shared<std::atomic<bool>>(true)) {
  redirectLogger("PeerReach");
}

PeerReachCoordinator::~PeerReachCoordinator() {
  alive_->store(false, std::memory_order_release);
  // The owner is going away: drop pending callbacks rather than completing into it. Owners
  // Cancel explicitly first (teardown) when they need completion.
  std::lock_guard lock(mu_);
  for (auto& [id, a] : attempts_) {
    a->settled.store(true, std::memory_order_release);
  }
  attempts_.clear();
}

void PeerReachCoordinator::SetDeps(PeerReachPorts ports) {
  bool lane_changed = false;
  {
    std::lock_guard lock(mu_);
    lane_changed = lane_ != ports.lane;
    lane_ = std::move(ports.lane);
    local_listen_addrs_ = std::move(ports.local_listen_addrs);
    now_ms_ = std::move(ports.now_ms);
  }
  dial_.store(ports.dial, std::memory_order_release);
  circuit_.store(ports.circuit, std::memory_order_release);
  if (lane_changed) {
    // Their steps and watchdogs were on the old lane, which drops them as its runtime stops.
    FailAll(Failure::Of(Err::Unavailable, "mesh stopped"));
  }
}

std::shared_ptr<pp::SerialExecutor> PeerReachCoordinator::Lane() const {
  std::lock_guard lock(mu_);
  return lane_;
}

int64_t PeerReachCoordinator::NowMs() const {
  std::function<int64_t()> now;
  {
    std::lock_guard lock(mu_);
    now = now_ms_;
  }
  return now ? now() : util::NowUnixMs();
}

bool PeerReachCoordinator::OnLane() const {
  const auto lane = Lane();
  return !lane || lane->RunsTasksOnCurrentThread();
}

void PeerReachCoordinator::SetSeedParkAwait(SeedParkAwait park) {
  std::lock_guard lock(mu_);
  seed_park_ = std::move(park);
}

void PeerReachCoordinator::SetDialBudgetMsForTest(const int budget_ms) {
  std::lock_guard lock(mu_);
  dial_budget_ms_ = budget_ms > 0 ? budget_ms : kDialBudgetMs;
}

PeerReachId PeerReachCoordinator::Ensure(PeerReachRequest request, Done on_done) {
  return Ensure(std::move(request), on_done ? DoneSeeing([on_done = std::move(on_done)](ReachRoe result, DialsSeen) {
                  on_done(std::move(result));
                })
                                            : DoneSeeing());
}

PeerReachId PeerReachCoordinator::Ensure(PeerReachRequest request, DoneSeeing on_done) {
  auto a = std::make_shared<Attempt>();
  a->req = std::move(request);
  a->on_done = std::move(on_done);
  {
    std::lock_guard lock(mu_);
    a->id = next_id_++;
    a->seed_park = seed_park_;
    a->dial_budget_ms = dial_budget_ms_;
    attempts_[a->id] = a;
  }
  const auto lane = Lane();
  if (!lane) {
    Finish(a, NoDialRegistry(), DialsSeen{});
    return a->id;
  }
  PostOn(lane, [this, alive = alive_, a]() {
    if (alive->load(std::memory_order_acquire)) {
      Start(a);
    }
  });
  return a->id;
}

void PeerReachCoordinator::AbandonDial(const std::string& key) {
  IDialRegistry* dial = dial_.load(std::memory_order_acquire);
  if (!dial || key.empty()) {
    return;
  }
  dial->AbortInflightDial(key);
  dial->ClearDialBackoff(key);
  if (auto ma = dial->PreferredMultiaddr(key)) {
    log().info << "abandon dial peer=" << LogKey(key) << " ma=" << logging::LogAddress(*ma);
  } else {
    log().info << "abandon dial peer=" << LogKey(key) << " ma=(none) dialable=" << (dial->IsDialable(key) ? 1 : 0);
  }
}

bool PeerReachCoordinator::Available() const {
  return dial_.load(std::memory_order_acquire) != nullptr;
}

bool PeerReachCoordinator::HasCircuitReach() const {
  return circuit_.load(std::memory_order_acquire) != nullptr;
}

bool PeerReachCoordinator::HasRelayHop(const std::string& key) const {
  IDialRegistry* dial = dial_.load(std::memory_order_acquire);
  return dial && !key.empty() && dial->HasPeerCircuitHop(key);
}

void PeerReachCoordinator::ForgetPath(const std::string& key) {
  IDialRegistry* dial = dial_.load(std::memory_order_acquire);
  if (!dial || key.empty()) {
    return;
  }
  dial->ClearPeerCircuitHop(key);
  dial->ClearDialBackoff(key);
}

void PeerReachCoordinator::ReleasePeer(const std::string& key) {
  IDialRegistry* dial = dial_.load(std::memory_order_acquire);
  if (!dial || key.empty()) {
    return;
  }
  dial->AbortInflightDial(key);
  dial->ClearPeerCircuitHop(key);
}

void PeerReachCoordinator::UpgradeToDirect(const std::string& peer_id, std::function<void(UpgradeRoe)> on_done) {
  if (!on_done) {
    return;
  }
  const auto lane = Lane();
  if (!lane) {
    on_done(Failure::Of(Err::Unavailable, "circuit reach not available"));
    return;
  }
  PostOn(lane, [this, alive = alive_, lane, peer_id, on_done = std::move(on_done)]() mutable {
    if (!alive->load(std::memory_order_acquire)) {
      return;
    }
    ICircuitHopReach* circuit = circuit_.load(std::memory_order_acquire);
    if (!circuit || peer_id.empty()) {
      on_done(peer_id.empty() ? Failure::Of(Err::BadRequest, "missing peer")
                              : Failure::Of(Err::Unavailable, "circuit reach not available"));
      return;
    }
    if (IDialRegistry* dial = dial_.load(std::memory_order_acquire); dial && !dial->AllowsDirect(peer_id)) {
      on_done(Failure::Of(Err::OutsideAudience,
                          "peer reach: the peer is outside the direct-connections audience (relay only)"));
      return;
    }
    log().info << "direct upgrade punch peer=" << logging::LogId(peer_id);
    // Circuit reach answers from inside its own handling: run the caller's continuation after it.
    circuit->TryUpgradeToDirectAsync(
        peer_id, [alive, lane, on_done = std::move(on_done)](CircuitReachRoe result) mutable {
          PostOn(lane, [alive, on_done = std::move(on_done), result = std::move(result)]() mutable {
            if (alive->load(std::memory_order_acquire)) {
              on_done(result ? UpgradeRoe() : UpgradeRoe(WrapCircuitFailure(result.error())));
            }
          });
        });
  });
}

void PeerReachCoordinator::AbortCircuitAttempts() {
  if (ICircuitHopReach* circuit = circuit_.load(std::memory_order_acquire)) {
    circuit->AbortPending();
  }
}

std::string PeerReachCoordinator::PreferDialKey(const std::string& alias, const std::string& peer_id) {
  IDialRegistry* dial = dial_.load(std::memory_order_acquire);
  if (peer_id.empty()) {
    return alias;
  }
  if (!dial) {
    return peer_id;
  }
  const bool alias_dialable = dial->IsDialable(alias);
  if (alias_dialable && !dial->IsDialableByOwnAddress(peer_id)) {
    if (auto ma = dial->HeldMultiaddr(alias)) {
      // A copy of what the book held for the alias: it proves nothing for the PeerId's key (Amp keeps proofs per key).
      (void)dial->RegisterUnprovenEndpoints(peer_id, {*ma});
    }
  }
  const bool peer_dialable = dial->IsDialable(peer_id);
  log().info << "dial key alias=" << LogKey(alias) << " peer_id=" << logging::LogId(peer_id)
             << " alias_dialable=" << (alias_dialable ? 1 : 0) << " peer_dialable=" << (peer_dialable ? 1 : 0);
  if (peer_dialable || !alias_dialable) {
    return peer_id;
  }
  log().info << "dial key keep alias (PeerId still undialable) alias=" << LogKey(alias);
  return alias;
}

void PeerReachCoordinator::Cancel(const PeerReachId id) {
  AttemptPtr a;
  {
    std::lock_guard lock(mu_);
    if (auto it = attempts_.find(id); it != attempts_.end()) {
      a = it->second;
    }
  }
  if (a) {
    Finish(a, Cancelled(), DialsSeen{});
  }
}

void PeerReachCoordinator::CancelAll() {
  FailAll(Cancelled());
}

void PeerReachCoordinator::FailAll(const Failure& failure) {
  std::unordered_map<PeerReachId, AttemptPtr> all;
  {
    std::lock_guard lock(mu_);
    all = attempts_;
  }
  for (auto& [id, a] : all) {
    Finish(a, failure, DialsSeen{});
  }
}

void PeerReachCoordinator::Finish(const AttemptPtr& a, ReachRoe result) {
  // A dial still out when the reach ends went out (a refusal for want of an address is told at once).
  const bool out = a->dial_went_out || a->assoc_inflight || a->lan_dial_inflight;
  Finish(a, std::move(result), DialsSeen{a->dial_unbooked && !out});
}

void PeerReachCoordinator::Finish(const AttemptPtr& a, ReachRoe result, const DialsSeen seen) {
  if (a->settled.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  {
    std::lock_guard lock(mu_);
    attempts_.erase(a->id);
  }
  DoneSeeing done = std::move(a->on_done);
  if (done) {
    done(std::move(result), seen);
  }
}

void PeerReachCoordinator::ScheduleTick(const AttemptPtr& a, const int delay_ms) {
  ScheduleOn(Lane(), std::chrono::milliseconds(delay_ms), [this, alive = alive_, a]() {
    if (alive->load(std::memory_order_acquire)) {
      Tick(a);
    }
  });
}

bool PeerReachCoordinator::AnyConnected(const Attempt& a) const {
  IDialRegistry* dial = dial_.load(std::memory_order_acquire);
  return dial && std::any_of(a.req.keys.begin(), a.req.keys.end(),
                             [dial](const std::string& k) { return dial->IsConnected(k); });
}

bool PeerReachCoordinator::AnyConnectedDirect(const Attempt& a) const {
  IDialRegistry* dial = dial_.load(std::memory_order_acquire);
  return dial && std::any_of(a.req.keys.begin(), a.req.keys.end(),
                             [dial](const std::string& k) { return dial->IsConnectedDirect(k); });
}

bool PeerReachCoordinator::AnyConnectedPunched(const Attempt& a) const {
  IDialRegistry* dial = dial_.load(std::memory_order_acquire);
  return dial && std::any_of(a.req.keys.begin(), a.req.keys.end(),
                             [dial](const std::string& k) { return dial->IsConnectedPunched(k); });
}

bool PeerReachCoordinator::AnyDialable(const Attempt& a) const {
  IDialRegistry* dial = dial_.load(std::memory_order_acquire);
  return dial && std::any_of(a.req.keys.begin(), a.req.keys.end(),
                             [dial](const std::string& k) { return dial->IsDialable(k); });
}

bool PeerReachCoordinator::AnyConnectedRelayed(const Attempt& a) const {
  IDialRegistry* dial = dial_.load(std::memory_order_acquire);
  return dial && std::any_of(a.req.keys.begin(), a.req.keys.end(),
                             [dial](const std::string& k) { return dial->IsConnectedRelayed(k); });
}

bool PeerReachCoordinator::AnyCircuitHop(const Attempt& a) const {
  IDialRegistry* dial = dial_.load(std::memory_order_acquire);
  return dial && std::any_of(a.req.keys.begin(), a.req.keys.end(),
                             [dial](const std::string& k) { return dial->HasPeerCircuitHop(k); });
}

bool PeerReachCoordinator::PreferredIsPublic(const Attempt& a) const {
  IDialRegistry* dial = dial_.load(std::memory_order_acquire);
  if (!dial) {
    return false;
  }
  for (const auto& k : a.req.keys) {
    if (auto ma = dial->PreferredMultiaddr(k); ma && !ma->empty()) {
      return MultiaddrHasPublicDialHost(*ma);
    }
  }
  return false;
}

bool PeerReachCoordinator::PreferredOnOurLan(const Attempt& a) const {
  IDialRegistry* dial = dial_.load(std::memory_order_acquire);
  std::function<std::vector<std::string>()> local;
  {
    std::lock_guard lock(mu_);
    local = local_listen_addrs_;
  }
  if (!dial || !local) {
    return false;
  }
  for (const auto& k : a.req.keys) {
    if (auto ma = dial->PreferredMultiaddr(k); ma && !ma->empty()) {
      if (!MultiaddrHasPrivateIpv4Host(*ma)) {
        return false;
      }
      const std::vector<std::string> mine = local();
      return std::any_of(mine.begin(), mine.end(), [&](const std::string& own) {
        return MultiaddrHasPrivateIpv4Host(own) && IsSameIpv4Subnet24(own, *ma);
      });
    }
  }
  return false;
}

void PeerReachCoordinator::ClearBackoff(const Attempt& a) {
  if (IDialRegistry* dial = dial_.load(std::memory_order_acquire)) {
    for (const auto& k : a.req.keys) {
      dial->ClearDialBackoff(k);
    }
  }
}

void PeerReachCoordinator::Start(const AttemptPtr& a) {
  assert(OnLane());
  if (a->settled.load(std::memory_order_acquire)) {
    return;
  }
  if (a->req.keys.empty() || a->Primary().empty()) {
    Finish(a, Failure::Of(Err::BadRequest, "missing peer key"));
    return;
  }
  if (!dial_.load(std::memory_order_acquire)) {
    Finish(a, NoDialRegistry());
    return;
  }
  if (a->req.mode == PeerReachMode::ExistingLinkOnly) {
    StartExistingLinkOnly(a);
    return;
  }
  if (a->req.role == PeerReachRole::Peer && !dial_.load(std::memory_order_acquire)->AllowsDirect(a->Primary())) {
    // A peer outside the audience: whatever the mode asked, the reach starts nothing direct and builds no punch.
    a->relay_only = true;
    a->req.race_circuit = false;
    a->req.allow_punch = false;
    a->lan_dial_done = true;
    a->assoc_started = true;
    a->assoc_done = true;
  }
  const bool circuit = circuit_.load(std::memory_order_acquire) != nullptr;
  const bool connected = AnyConnected(*a);
  // IsDialable (has_endpoint) is not Connected — seen in dogfooding: a dialable skip then hung
  // OpenChannel on connected=0. Only a Connected link is reused.
  if (connected && !a->req.exclude_direct && !a->req.fresh_link) {
    PeerReachResult r;
    r.kind = AnyConnectedDirect(*a) ? PeerLinkKind::Direct : PeerLinkKind::Relayed;
    r.reused_link = true;
    log().info << "peer connected peer=" << a->Primary() << " path=" << PeerLinkKindName(r.kind) << " reused=1";
    Finish(a, r);
    return;
  }
  if (connected && a->req.fresh_link) {
    // Amp can still report the old link Connected after the peer changed network. Drop it
    // so the dial below uses fresh DialBook candidates.
    IDialRegistry* dial = dial_.load(std::memory_order_acquire);
    for (const auto& k : a->req.keys) {
      if (dial->IsConnected(k)) {
        dial->DropLink(k);
      }
    }
    log().info << "fresh link: dropped stale connected link peer=" << a->Primary();
  }
  a->seed_park_preassoc_done = !a->seed_park || !circuit || a->relay_only; // that park guards a direct dial
  a->seed_park_ok = !a->seed_park || !circuit;
  log().info << "reach start peer=" << a->Primary() << " mode=" << (a->IsAwait() ? "await" : "reach")
             << " dialable=" << (AnyDialable(*a) ? 1 : 0) << " connected=" << (connected ? 1 : 0)
             << " exclude_direct=" << (a->req.exclude_direct ? 1 : 0) << " has_circuit_reach=" << (circuit ? 1 : 0)
             << " race_circuit=" << (a->req.race_circuit ? 1 : 0) << " relay_only=" << (a->relay_only ? 1 : 0)
             << " budget_ms=" << a->dial_budget_ms;

  a->started_ms = NowMs();
  a->deadline_ms = a->started_ms + a->dial_budget_ms;
  // Hard deadline independent of the tick chain (dogfooding: EnsureAssociation never called
  // back). Covers the peer's dial overlap + circuit slack, or an await's hold (H013). Must
  // not touch dial state — it can fire mid-StartBridge and race PeerLinkManager::FinishDial (dogfooding).
  const int64_t watchdog_ms =
      std::max(a->dial_budget_ms + kPeerDialOverlapMs + kCircuitEnsureBudgetMs, AwaitHoldMs(*a)) + 250;
  ScheduleOn(Lane(), std::chrono::milliseconds(watchdog_ms), [this, alive = alive_, a]() {
    if (!alive->load(std::memory_order_acquire) || a->settled.load(std::memory_order_acquire)) {
      return;
    }
    log().warning << "reach deadline watchdog peer=" << a->Primary() << " last=" << a->last_error.message;
    Finish(a, a->last_error);
  });
  Tick(a);
}

void PeerReachCoordinator::StartExistingLinkOnly(const AttemptPtr& a) {
  if (AnyConnected(*a)) {
    PeerReachResult r;
    r.kind = AnyConnectedDirect(*a) ? PeerLinkKind::Direct : PeerLinkKind::Relayed;
    r.reused_link = true;
    log().info << "peer connected peer=" << a->Primary() << " path=" << PeerLinkKindName(r.kind)
               << " reused=1 mode=existing-link-only";
    Finish(a, r);
    return;
  }
  Finish(a, Failure::Of(Err::NoEndpoint,
                        "peer reach: no link to the peer, and this reach makes none "
                        "(existing link only)"));
}

int64_t PeerReachCoordinator::AwaitHoldMs(const Attempt& a) {
  return a.IsAwait() ? std::max<int64_t>(a.req.await_hold_ms, 0) : 0;
}

bool PeerReachCoordinator::TrySettleConnected(const AttemptPtr& a) {
  const bool mutating =
      (a->circuit_inflight && !a->seed_park_inflight) || (a->assoc_started && !a->assoc_done) || a->lan_dial_inflight;
  const bool wait_for_circuit = a->req.exclude_direct && !a->circuit_started && !AnyCircuitHop(*a);
  // exclude_direct wants the relay: the direct link the caller already has does not settle it.
  const bool have_link = a->req.exclude_direct ? AnyConnectedRelayed(*a) : AnyConnected(*a);
  if (mutating || wait_for_circuit || !have_link) {
    return false;
  }
  PeerReachResult r;
  // The relay carrier also reads "connected" — only ADP counts as direct / punched.
  if (a->req.exclude_direct || AnyCircuitHop(*a) || !AnyConnectedDirect(*a)) {
    r.kind = PeerLinkKind::Relayed;
  } else if (a->punch_kicked || AnyConnectedPunched(*a)) {
    r.kind = PeerLinkKind::Punched;
  } else {
    r.kind = PeerLinkKind::Direct;
  }
  log().info << "peer connected peer=" << a->Primary() << " path=" << PeerLinkKindName(r.kind);
  Finish(a, r);
  return true;
}

void PeerReachCoordinator::Tick(const AttemptPtr& a) {
  assert(OnLane());
  if (a->settled.load(std::memory_order_acquire)) {
    return;
  }
  if (!dial_.load(std::memory_order_acquire)) {
    Finish(a, NoDialRegistry());
    return;
  }
  // PeerLinkManager is Amp-IO only: do not read link state while our own EnsureAssociation or
  // circuit StartBridge is mutating it (dogfooding). Hop registry reads are mutexed.
  if (TrySettleConnected(a)) {
    return;
  }
  if (a->seed_park_inflight || a->lan_dial_inflight) {
    // The park answers by its own timeout (the LAN dial by its short one); until then only the
    // peer connecting moves us on.
    ScheduleTick(a, kPollMs);
    return;
  }
  if (NowMs() >= a->deadline_ms) {
    // Never AbortPending a live StartBridge because punch / assoc burned the short budget.
    if (a->circuit_inflight) {
      ScheduleTick(a, kPollMs);
      return;
    }
    const bool circuit = circuit_.load(std::memory_order_acquire) != nullptr;
    if (circuit && !a->circuit_started) {
      // The dial budget is spent and no circuit was tried yet: pivot now — whether the dial hung,
      // or its last miss left the pivot to a poll that ran late (a slow timer must not turn
      // "try the circuit" into "fail").
      if (a->assoc_started && !a->assoc_done) {
        log().warning << "EnsureAssociation hung peer=" << a->Primary() << " pivoting to circuit";
      }
      a->assoc_started = true;
      a->assoc_done = true;
    } else {
      log().warning << "peer still not connected peer=" << a->Primary() << " last=" << a->last_error.message
                    << " circuit_started=" << (a->circuit_started ? 1 : 0)
                    << " assoc_started=" << (a->assoc_started ? 1 : 0);
      Finish(a, a->last_error);
      return;
    }
  }
  if (a->circuit_inflight || (a->assoc_started && !a->assoc_done)) {
    // Assoc / circuit callbacks drive progress; keep polling for the deadline only — unless the
    // circuit races the dial (race_circuit): then the other side's redial or the punch may be due.
    if (!MaybeRaceStep(a)) {
      ScheduleTick(a, kPollMs);
    }
    return;
  }
  if (MaybeParkBeforePrivateDial(a) || MaybeStartAssociation(a) || MaybePunchAfterRace(a) || MaybeStartCircuit(a)) {
    return;
  }
  ScheduleTick(a, kPollMs);
}

bool PeerReachCoordinator::MaybeParkBeforePrivateDial(const AttemptPtr& a) {
  // Dual-NAT: a private Preferred dial shares ADP UDP with the seed hop warm. Park on the seed
  // first so it owns the socket alone (dogfooding). A timeout must not count as parked — that skipped a real park
  // before punch and ServeDial saw "endpoint not registered" (88e16f5c).
  if (a->seed_park_preassoc_done || !circuit_.load(std::memory_order_acquire) || PreferredIsPublic(*a)) {
    return false;
  }
  // A peer on our LAN: its private dial cannot be the dual-NAT case the park guards against, and
  // needs no seed — dial it first, briefly (a gone seed used to hold this dial for the whole park).
  if (MaybeDialOnOurLan(a)) {
    return true;
  }
  a->seed_park_preassoc_done = true;
  a->seed_park_inflight = true;
  log().info << "seed park before private Preferred peer=" << a->Primary();
  a->seed_park(
      [this, alive = alive_, lane = Lane(), a](bool parked) {
        PostOn(lane, [this, alive, a, parked]() {
          if (!alive->load(std::memory_order_acquire)) {
            return;
          }
          a->seed_park_inflight = false;
          a->seed_park_ok = parked;
          log().info << "seed park (pre-assoc) parked=" << (parked ? 1 : 0);
          Tick(a);
        });
      },
      kSeedParkAwaitMs);
  ScheduleTick(a, kPollMs);
  return true;
}

bool PeerReachCoordinator::MaybeDialOnOurLan(const AttemptPtr& a) {
  IDialRegistry* dial = dial_.load(std::memory_order_acquire);
  if (a->lan_dial_done || a->relay_only || a->IsAwait() || a->req.exclude_direct || !dial || !PreferredOnOurLan(*a)) {
    return false;
  }
  a->lan_dial_done = true;
  a->lan_dial_inflight = true;
  log().info << "same-LAN dial before the seed park peer=" << a->Primary();
  dial->EnsureAssociation(a->Primary(), a->req.role, [this, alive = alive_, lane = Lane(), a](DialRoe assoc) {
    if (!alive->load(std::memory_order_acquire) || !a->lan_dial_inflight) {
      return; // abandoned at kLanDialMs: the park went on without it
    }
    // Runs inside FinishDial, on the lane: no longer out (the timer below sees it), continue after.
    a->lan_dial_inflight = false;
    const bool ok = static_cast<bool>(assoc);
    (!ok && assoc.error().GetCode() == DialErr::EndpointNotRegistered ? a->dial_unbooked : a->dial_went_out) = true;
    const bool connected_now = ok && AnyConnected(*a);
    const bool direct_now = connected_now && AnyConnectedDirect(*a);
    PostOn(lane, [this, alive, a, ok, connected_now, direct_now]() {
      if (alive->load(std::memory_order_acquire)) {
        OnLanDialDone(a, ok, connected_now, direct_now);
      }
    });
  });
  ScheduleOn(Lane(), std::chrono::milliseconds(kLanDialMs), [this, alive = alive_, a]() {
    if (!alive->load(std::memory_order_acquire) || !a->lan_dial_inflight ||
        a->settled.load(std::memory_order_acquire)) {
      return;
    }
    a->lan_dial_inflight = false;
    a->dial_went_out = true;
    log().info << "same-LAN dial no answer in " << kLanDialMs << " ms peer=" << a->Primary() << " (parking)";
    AbandonDial(a->Primary());
    Tick(a);
  });
  ScheduleTick(a, kPollMs);
  return true;
}

void PeerReachCoordinator::OnLanDialDone(const AttemptPtr& a, const bool ok, const bool connected_now,
                                         const bool direct_now) {
  if (a->settled.load(std::memory_order_acquire)) {
    return;
  }
  if (ok && connected_now) {
    PeerReachResult r;
    r.kind = direct_now ? PeerLinkKind::Direct : PeerLinkKind::Relayed;
    log().info << "same-LAN dial ok peer=" << a->Primary() << " path=" << PeerLinkKindName(r.kind);
    Finish(a, r);
    return;
  }
  log().info << "same-LAN dial missed peer=" << a->Primary() << " (parking)";
  ClearBackoff(*a);
  Tick(a);
}

bool PeerReachCoordinator::MaybeStartAssociation(const AttemptPtr& a) {
  // exclude_direct wants a relayed link: a direct dial can only land the link it excludes (it used
  // to "succeed" on the call's own direct link once the circuit missed — hard-lab flip).
  if (a->req.exclude_direct || a->relay_only) {
    return false;
  }
  if (a->assoc_started) {
    return false;
  }
  if (!AnyDialable(*a)) {
    a->dial_unbooked = true; // the reach's own read, as it was to dial
    return false;
  }
  const bool circuit = circuit_.load(std::memory_order_acquire) != nullptr;
  const bool public_preferred = PreferredIsPublic(*a);
  // Await: never dial a private Preferred — that UDP path drops the seed link the peer's
  // ServeDial needs us Connected on (dogfooding). Reach: skip it only after a successful seed park (H010
  // CircuitServeDialPolicy).
  const bool await_skip_private = a->IsAwait() && circuit && !public_preferred;
  if (await_skip_private || ShouldSkipPrivatePreferredDialAfterSeedPark(a->seed_park_ok, public_preferred)) {
    a->assoc_started = true;
    a->assoc_done = true;
    log().info << "skip EnsureAssociation private Preferred" << (await_skip_private ? " (await)" : " (seed parked)")
               << " peer=" << a->Primary();
    return false; // fall through to circuit / punch
  }
  IDialRegistry* dial = dial_.load(std::memory_order_acquire);
  a->assoc_started = true;
  a->assoc_inflight = true;
  ++a->assoc_attempts;
  log().info << "EnsureAssociation start peer=" << a->Primary() << " attempt=" << a->assoc_attempts
             << " mode=" << (a->IsAwait() ? "await" : "reach");
  // Both modes dial (simultaneous open); Amp A026 elects one PeerLink.
  dial->EnsureAssociation(a->Primary(), a->req.role, [this, alive = alive_, lane = Lane(), a](DialRoe assoc) {
    if (!alive->load(std::memory_order_acquire)) {
      return;
    }
    // Runs inside FinishDial — snapshot link state, and continue after it.
    const bool connected_now = static_cast<bool>(assoc) && AnyConnected(*a);
    const bool direct_now = connected_now && AnyConnectedDirect(*a);
    PostOn(lane, [this, alive, a, assoc = std::move(assoc), connected_now, direct_now]() mutable {
      if (alive->load(std::memory_order_acquire)) {
        OnAssociationDone(a, std::move(assoc), connected_now, direct_now);
      }
    });
  });
  // Wait for assoc to finish before StartBridge so the two ADP handshakes never overlap — unless the
  // caller asked to race them (race_circuit).
  (void)MaybeRaceCircuit(a);
  ScheduleTick(a, kPollMs);
  return true;
}

void PeerReachCoordinator::OnAssociationDone(const AttemptPtr& a, DialRoe assoc, const bool connected_now,
                                             const bool direct_now) {
  a->assoc_inflight = false;
  if (a->settled.load(std::memory_order_acquire)) {
    return;
  }
  if (assoc) {
    a->dial_went_out = true;
    a->assoc_done = true;
    if (connected_now) {
      PeerReachResult r;
      // A dial that lands while the peer is punched took the way the punch opened (Amp marks the link Punched).
      r.kind = !direct_now               ? PeerLinkKind::Relayed
               : AnyConnectedPunched(*a) ? PeerLinkKind::Punched
                                         : PeerLinkKind::Direct;
      log().info << "EnsureAssociation ok peer=" << a->Primary() << " path=" << PeerLinkKindName(r.kind);
      Finish(a, r);
      return;
    }
    // Handshake finished without a Connected link — treat like a miss for re-dial.
    log().info << "EnsureAssociation ok but not connected peer=" << a->Primary();
    ClearBackoff(*a);
    if (NowMs() + kAssocRedialBackoffMs < RedialUntilMs(*a)) {
      a->assoc_done = false;
      ScheduleRedial(a);
      return;
    }
  } else {
    // Answered EndpointNotRegistered: the key was not in the dial book (when the dial asked, or while it waited on its
    // host name's address: DialsSeen says what that costs).
    (assoc.error().GetCode() == DialErr::EndpointNotRegistered ? a->dial_unbooked : a->dial_went_out) = true;
    const Failure miss = WrapLinkFailure(assoc.error());
    // After the punch of a raced circuit, the circuit's miss stays the reach's answer: a redial's says less.
    if (!(a->race_punch_started && a->last_error.GetCode() == Err::CircuitFailed)) {
      a->last_error = miss;
    }
    log().info << "EnsureAssociation miss peer=" << a->Primary() << " err=" << miss.message
               << " attempt=" << a->assoc_attempts;
    // The dial already finished (this callback): ClearDialBackoff only. AbortInflightDial on a
    // Backoff link schedules a second drop racing FinishDial (dogfooding).
    ClearBackoff(*a);
    // Re-dial within budget. assoc_done stays false so circuit / punch waits for the next attempt (otherwise a 250 ms
    // poll pivots before the peer opens its hole). Not after a version mismatch: the peer answered, in another version,
    // and would answer a re-dial the same.
    a->dial_version_mismatch = a->dial_version_mismatch || miss.GetCode() == Err::VersionMismatch;
    if (!a->dial_version_mismatch && NowMs() + kAssocRedialBackoffMs < RedialUntilMs(*a)) {
      ScheduleRedial(a);
      return;
    }
    a->assoc_done = true; // budget spent (or a version mismatch) — allow circuit / punch
  }
  ScheduleTick(a, kPollMs);
}

void PeerReachCoordinator::ScheduleRedial(const AttemptPtr& a) {
  ScheduleOn(Lane(), std::chrono::milliseconds(kAssocRedialBackoffMs), [this, alive = alive_, a]() {
    if (!alive->load(std::memory_order_acquire)) {
      return;
    }
    a->assoc_started = false;
    a->assoc_done = false;
    Tick(a);
  });
}

bool PeerReachCoordinator::MaybeStartCircuit(const AttemptPtr& a) {
  if (!circuit_.load(std::memory_order_acquire) || a->circuit_started) {
    return false;
  }
  const bool due = a->req.exclude_direct || a->relay_only || !AnyDialable(*a) || (a->assoc_done && !AnyConnected(*a));
  if (!due) {
    return false;
  }
  // Await: punch only and wait for the peer's circuit. Building our own toward the reacher fails
  // with "endpoint not registered" when fleet seeds do not see it (dogfooding).
  const bool allow_circuit = !a->IsAwait() || a->req.exclude_direct;
  BeginCircuit(a, allow_circuit ? CircuitStep::CircuitThenPunch : CircuitStep::PunchOnly);
  ScheduleTick(a, kPollMs);
  return true;
}

void PeerReachCoordinator::BeginCircuit(const AttemptPtr& a, const CircuitStep step) {
  a->circuit_started = true;
  a->circuit_inflight = true;
  a->punch_kicked = step != CircuitStep::RaceCircuit;
  const bool allow_circuit = step != CircuitStep::PunchOnly;
  const int64_t now = NowMs();
  if (allow_circuit) {
    a->deadline_ms = std::max(a->deadline_ms, now + kCircuitEnsureBudgetMs);
  } else if (a->dial_budget_ms >= kDialBudgetMs) {
    // Production await: cover the peer's dial overlap + circuit slack (gtests keep a short budget).
    a->deadline_ms = std::max(a->deadline_ms, now + kPeerDialOverlapMs + kCircuitEnsureBudgetMs);
  }
  if (!allow_circuit) {
    // An await's hold (H013): the peer may only start its circuit once our answer crossed its inbox.
    a->deadline_ms = std::max(a->deadline_ms, a->started_ms + AwaitHoldMs(*a));
  }
  log().info << "circuit/punch start peer=" << a->Primary() << " circuit_budget_ms=" << kCircuitEnsureBudgetMs
             << " allow_circuit=" << (allow_circuit ? 1 : 0)
             << (step == CircuitStep::RaceCircuit ? " (beside the direct dial)" : "");
  // Always confirm a Connected seed before StartBridge / punch-wait: the pre-assoc park may have
  // timed out, or a later private dial dropped the hop link (dogfooding).
  if (!a->seed_park) {
    KickCircuit(a, step);
    return;
  }
  a->seed_park_inflight = true;
  a->seed_park(
      [this, alive = alive_, lane = Lane(), a, step](bool parked) {
        PostOn(lane, [this, alive, a, step, parked]() {
          if (!alive->load(std::memory_order_acquire)) {
            return;
          }
          a->seed_park_inflight = false;
          a->seed_park_ok = parked;
          log().info << "seed park before circuit/punch peer=" << a->Primary() << " parked=" << (parked ? 1 : 0);
          KickCircuit(a, step);
        });
      },
      kSeedParkAwaitMs);
}

bool PeerReachCoordinator::MaybeRaceCircuit(const AttemptPtr& a) {
  // Only a dial to a public Preferred is raced: a private one shares the ADP socket with the seed
  // park the circuit starts with (dogfooding) — it goes after a failed park, alone, as before.
  const bool racing = a->req.race_circuit && !a->IsAwait() && !a->req.exclude_direct;
  if (!racing || a->circuit_started || !circuit_.load(std::memory_order_acquire) || !PreferredIsPublic(*a)) {
    return false;
  }
  a->raced = true;
  BeginCircuit(a, CircuitStep::RaceCircuit);
  return true;
}

bool PeerReachCoordinator::MaybeRaceStep(const AttemptPtr& a) {
  if (!a->raced) {
    return false;
  }
  // The dial's redial beside the circuit (the peer may be dialing us too), within its budget.
  if (!a->assoc_started && MaybeStartAssociation(a)) {
    return true;
  }
  return MaybePunchAfterRace(a);
}

bool PeerReachCoordinator::MaybePunchAfterRace(const AttemptPtr& a) {
  if (!a->raced || a->race_punch_started || a->circuit_inflight || AnyConnected(*a)) {
    return false;
  }
  // The punch shares the peer's ADP path with our dial: it waits until the dial is done (missed with
  // its budget spent, or still out past the budget — the pivot's rule).
  const bool dial_out = a->assoc_started && !a->assoc_done;
  if (dial_out && NowMs() < PunchMayStartMs(*a)) {
    return false;
  }
  if (!a->assoc_done && !dial_out && AnyDialable(*a) && NowMs() < PunchMayStartMs(*a)) {
    return false; // a redial is due first
  }
  a->race_punch_started = true;
  a->circuit_inflight = true;
  a->punch_kicked = true;
  log().info << "punch after the raced circuit missed peer=" << a->Primary();
  KickCircuit(a, CircuitStep::PunchAfterRace);
  ScheduleTick(a, kPollMs);
  return true;
}

int64_t PeerReachCoordinator::PunchMayStartMs(const Attempt& a) {
  return a.started_ms + a.dial_budget_ms;
}

bool PeerReachCoordinator::RacePunchDone(const Attempt& a) {
  return a.race_punch_started && !a.circuit_inflight;
}

int64_t PeerReachCoordinator::RedialUntilMs(const Attempt& a) {
  return a.raced && !RacePunchDone(a) ? PunchMayStartMs(a) : a.deadline_ms;
}

void PeerReachCoordinator::KickCircuit(const AttemptPtr& a, const CircuitStep step) {
  if (a->settled.load(std::memory_order_acquire)) {
    a->circuit_inflight = false;
    return;
  }
  if (step == CircuitStep::PunchOnly && !a->req.allow_punch) {
    // Punch-only await with punching off: nothing to kick — the tick waits for the peer's circuit.
    a->circuit_inflight = false;
    log().info << "await without punch (path policy) peer=" << a->Primary();
    return;
  }
  ICircuitHopReach* circuit = circuit_.load(std::memory_order_acquire);
  if (!circuit) {
    a->circuit_inflight = false;
    return;
  }
  auto on_via = [this, alive = alive_, lane = Lane(), a](CircuitReachRoe via) {
    if (!alive->load(std::memory_order_acquire)) {
      return;
    }
    // Finishes inside circuit reach's handling — snapshot, and continue after it.
    const bool connected_now = a->req.exclude_direct ? AnyConnectedRelayed(*a) : AnyConnected(*a);
    // Connected only through a relay carrier is not a punch.
    const bool relayed_now = a->req.exclude_direct || AnyCircuitHop(*a) || (connected_now && !AnyConnectedDirect(*a));
    PostOn(lane, [this, alive, a, via = std::move(via), connected_now, relayed_now]() mutable {
      if (alive->load(std::memory_order_acquire)) {
        OnCircuitDone(a, std::move(via), connected_now, relayed_now);
      }
    });
  };
  switch (step) {
    case CircuitStep::CircuitThenPunch:
      if (a->req.exclude_direct) {
        // A relayed link is the point (TX-only escalation, relay standby): a direct link does not count.
        circuit->TryEnsureRelayedAsync(a->Primary(), std::move(on_via), a->req.circuit_standby_priority);
      } else if (a->relay_only) {
        // Outside the audience: the circuit alone, never its punch.
        circuit->TryEnsureCircuitOnlyWithAsync(a->Primary(), std::move(on_via), CircuitHintsOf(a->req));
      } else {
        circuit->TryEnsurePeerReachableWithAsync(a->Primary(), std::move(on_via), /*allow_circuit=*/true,
                                                 CircuitHintsOf(a->req));
      }
      return;
    case CircuitStep::PunchOnly:
    case CircuitStep::PunchAfterRace:
      circuit->TryEnsurePeerReachableWithAsync(a->Primary(), std::move(on_via), /*allow_circuit=*/false,
                                               CircuitHintsOf(a->req));
      return;
    case CircuitStep::RaceCircuit:
      circuit->TryEnsureCircuitOnlyWithAsync(a->Primary(), std::move(on_via), CircuitHintsOf(a->req));
      return;
  }
}

void PeerReachCoordinator::OnCircuitDone(const AttemptPtr& a, CircuitReachRoe via, const bool connected_now,
                                         const bool relayed_now) {
  a->circuit_inflight = false;
  if (a->settled.load(std::memory_order_acquire)) {
    return;
  }
  // has_endpoint / punch "ok" is not PeerLink Connected — seen in dogfooding: via_ok=1, connected=0.
  if (connected_now) {
    PeerReachResult r;
    r.kind = relayed_now ? PeerLinkKind::Relayed : PeerLinkKind::Punched;
    log().info << "peer reachable via circuit/punch peer=" << a->Primary() << " path=" << PeerLinkKindName(r.kind)
               << " via_ok=" << (via ? 1 : 0);
    Finish(a, r);
    return;
  }
  // The punch after a raced circuit was the last resort: the circuit's miss says more, when there was one.
  const bool keep_circuit_error = a->race_punch_started && a->last_error.GetCode() == Err::CircuitFailed;
  if (!keep_circuit_error) {
    a->last_error = via ? Failure::Of(Err::NotConnected, "peer not connected after circuit/punch")
                        : WrapCircuitFailure(via.error());
  }
  log().info << "circuit/punch miss peer=" << a->Primary() << " err=" << a->last_error.message
             << " via_ok=" << (via ? 1 : 0);
  // A relay-only reach (standby / TX-only escalation) is ours alone: nobody else builds that circuit.
  if (a->req.exclude_direct) {
    Finish(a, a->last_error);
    return;
  }
  // Our own circuit missed, but the peer reaches for us too: its dial or circuit can still
  // land. Wait the peer-dial overlap for it, as the awaiting side does, instead of failing on the
  // spent dial budget (the caller gave up at 15 s while the callee's relay link was coming
  // up). The hard watchdog still caps the whole reach.
  const int64_t peer_window_ms = a->dial_budget_ms >= kDialBudgetMs ? kPeerDialOverlapMs : a->dial_budget_ms;
  a->deadline_ms = std::max(a->deadline_ms, NowMs() + peer_window_ms);
  // The punch of a raced circuit is done: the dial goes on redialing until the deadline, as a reach that does not race
  // does (a dial still out redials from its own miss).
  const bool dial_out = a->assoc_started && !a->assoc_done;
  if (a->race_punch_started && !dial_out && !a->dial_version_mismatch && AnyDialable(*a) &&
      NowMs() + kAssocRedialBackoffMs < RedialUntilMs(*a)) {
    log().info << "redial after the raced circuit's punch peer=" << a->Primary();
    ScheduleRedial(a);
    return;
  }
  ScheduleTick(a, kPollMs);
}

} // namespace pp::mesh
