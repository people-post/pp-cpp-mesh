#include "mesh/reach/CircuitRendezvousCoordinator.h"
#include "mesh/host/ChatPeerLinks.h"
#include "mesh/host/MeshHostInternal.h"

#include "mesh/types/MeshHopDial.h"
#include "mesh/l4/circuit/client/AmpCircuitHopRegistry.h"
#include "mesh/l4/circuit/CircuitRendezvousPolicy.h"
#include "mesh/l4/circuit/client/CircuitClientCoordinator.h"
#include "mesh/reach/PeerReachSelect.h"
#include "common/LogText.h"
#include "mesh/shared/LogKey.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <unordered_map>
#include <unordered_set>
namespace pp::mesh {
namespace {

/**
 * A rendezvous relay must be directly reachable: a peer we only reach through a relay carrier
 * (typically the call peer itself) cannot relay for us — reserving on it just sends op=reserve
 * over the peer's own carrier ("circuit-relay service not ready"), every renewal (dogfooding).
 */
bool ReachableOnlyViaCarrier(IChatPeerLinks& links, const std::string& peer_id) {
  const pp::amp::LinkSnapshotEx snap = links.SnapshotByPeerId(peer_id);
  return snap.transport == pp::amp::TransportClass::Carrier && snap.base.phase == pp::amp::PeerLinkPhase::Connected;
}

void RegisterDialableEndpoint(IChatPeerLinks& links, const MeshHopCandidate& hop) {
  if (!hop.peer_id.empty() && !hop.multiaddr.empty() && IsAdpMultiaddr(hop.multiaddr) &&
      CircuitHopDialBookAllowsRegister(hop.multiaddr)) {
    // A hop the DHT found is another peer's word: unproved. The others are the app's or the configuration's choice
    // (contacts, directory nodes, seeds), registered as its word (docs/PEER_REACH.md § 4.2a).
    if (hop.affinity == MeshHopAffinity::DhtDiscovered) {
      (void)links.RegisterUnprovenEndpoint(hop.peer_id, hop.multiaddr);
    } else {
      (void)links.RegisterEndpoint(hop.peer_id, hop.multiaddr);
    }
  }
}

/**
 * Once ≥1 seed is Connected, how long the park still waits for the others (the dialer may bridge
 * through any seed — seen in dogfooding). Before: the whole 12 s deadline whenever one seed was
 * unreachable, which delayed the answerer's call accept by 12 s.
 */
constexpr std::chrono::milliseconds kSeedParkGrace{2000};

/**
 * A Connected seed heard from longer ago than this is asked to prove it is alive before a park
 * counts it (docs/PEER_REACH.md § 8): a seed that died keeps reading Connected for its whole
 * liveness window, and a call would go for a circuit through it. A live one answers in a round trip.
 */
constexpr std::chrono::milliseconds kSeedHeardWithin{5000};

/** A park's cold relay that has not answered this long gives way to the next (ReserveColdSurface). */
constexpr std::chrono::milliseconds kColdParkStagger{750};

} // namespace

/** One EnsureBootstrapSeedParkedAsync wait: settles once (listener, deadline or immediate check). */
struct CircuitRendezvousCoordinator::SeedPark {
  std::atomic<bool> settled{false};
  pp::amp::AmpRuntime* runtime = nullptr;
  std::atomic<pp::amp::PeerConnectedListenerId> listener_id{0};
  /** The mesh's io lane: its timers (Amp's clock) and where the park's checks run. */
  std::shared_ptr<pp::SerialExecutor> lane;
  std::atomic<uint64_t> deadline_timer{0};
  /** Armed when the first seed connects: the rest get a short grace, not the whole deadline. */
  std::atomic<uint64_t> grace_timer{0};
  std::function<void(bool)> on_done;
  /** When the deadline answers; redials (io lane only) are weighed against what is left of it. */
  std::chrono::steady_clock::time_point deadline_at{};
  int redials = 0;
  /** Seeds being asked to prove they are alive (io lane only); counted once they answer. */
  std::unordered_set<std::string> verifying;
  bool verify_started = false;
};

/** Cold dial + reserve over the selected cold relays, staggered, until enough are live. */
struct CircuitRendezvousCoordinator::ColdPark {
  std::vector<MeshHopCandidate> hops;
  /** The next hop to dial (io lane only). */
  size_t next = 0;
  /** Relays reserved on so far (Connected at the start, then each cold one that associated). */
  size_t live = 0;
  /** Dialed whatever `live` says (the sticky R1). */
  std::string must_dial;
};

CircuitRendezvousCoordinator::CircuitRendezvousCoordinator() {
  redirectLogger("CircuitRendezvous");
}

CircuitRendezvousCoordinator::~CircuitRendezvousCoordinator() {
  Invalidate();
}

void CircuitRendezvousCoordinator::SetDeps(CircuitRendezvousDeps deps) {
  deps_ = std::move(deps);
}

void CircuitRendezvousCoordinator::NoteChosenRelay(const std::string& relay_peer_id) {
  if (relay_peer_id.empty()) {
    return;
  }
  // The sticky R1 is read while ordering the park surface, on the IO strand: written there too.
  PostIoOrRun(deferred_.Bind([this, relay_peer_id]() { chosen_circuit_r1_ = relay_peer_id; }));
}

void CircuitRendezvousCoordinator::Invalidate() {
  RemoveReparkListener();
  deferred_.Invalidate();
  // Their deadlines are timers on the mesh's lane, which its runtime drops as it stops: answer now.
  std::vector<std::weak_ptr<SeedPark>> parks;
  {
    std::lock_guard lock(parks_mu_);
    parks.swap(parks_);
  }
  for (const auto& weak : parks) {
    if (auto park = weak.lock()) {
      AbandonSeedPark(park);
    }
  }
}

void CircuitRendezvousCoordinator::Clear() {
  Invalidate();
  chosen_circuit_r1_.clear();
}

std::vector<MeshHopCandidate> CircuitRendezvousCoordinator::RendezvousCandidates(
    const std::string& exclude_peer_id) const {
  std::vector<MeshHopCandidate> hops =
      deps_.rendezvous_candidates ? deps_.rendezvous_candidates() : std::vector<MeshHopCandidate>{};
  // The merged surface can contain this node's own PeerId (and the target's); reserving on
  // ourselves burns a 7-15 s dial budget per attempt.
  std::string self_peer_id;
  if (MeshHost* m = mesh(); m && MeshHostInternal::Amp(*m)) {
    self_peer_id = MeshHostInternal::Amp(*m)->LocalPeerId();
  }
  std::erase_if(hops, [&](const MeshHopCandidate& hop) {
    return hop.peer_id.empty() || hop.peer_id == exclude_peer_id ||
           (!self_peer_id.empty() && hop.peer_id == self_peer_id);
  });
  return hops;
}

bool CircuitRendezvousCoordinator::OnSurface(const std::string& peer_id) const {
  const auto surface = RendezvousCandidates();
  return std::any_of(surface.begin(), surface.end(),
                     [&](const MeshHopCandidate& hop) { return hop.peer_id == peer_id; });
}

std::vector<std::string> CircuitRendezvousCoordinator::DialableRelayIds(const std::string& exclude_peer_id) const {
  std::vector<std::string> relay_ids;
  MeshHost* m = mesh();
  auto chat = m ? MeshHostInternal::ChatDeps(*m) : std::nullopt;
  IChatPeerLinks* links = chat ? &chat->links : nullptr;
  AmpCircuitHopRegistry* amp_hops = m ? MeshHostInternal::AmpCircuitHops(*m) : nullptr;
  if (!links && !amp_hops) {
    return relay_ids;
  }
  const int64_t now = PeerReachRecord::NowMs();
  for (const MeshHopCandidate& hop : RendezvousCandidates(exclude_peer_id)) {
    if (!(links && links->IsConnected(hop.peer_id)) && ReachHeldDown(Facts(hop.peer_id), now)) {
      continue; // the record says it is gone: a StartBridge through it would only time out
    }
    // Dogfood: directory/contact hop MAs are often RFC1918 advertise addrs. Unconditional
    // RegisterEndpoint overwrites a seed-warmed public PreferredMultiaddr and StartBridge
    // then fails with `adp udp :send to`. Only write dialable hosts; keep existing endpoint.
    if (links && !hop.multiaddr.empty()) {
      RegisterDialableEndpoint(*links, hop);
    } else if (links) {
      if (auto ma = links->PreferredMultiaddr(hop.peer_id); ma && CircuitHopDialBookAllowsRegister(*ma)) {
        (void)links->RegisterUnprovenEndpoint(hop.peer_id, *ma); // puts back what the book held
      }
    }
    bool amp_ok = false;
    if (links && links->GetLinkSnapshot(hop.peer_id).has_endpoint) {
      // Capability ingest can replace a public seed Preferred with /ip4/0.0.0.0 listen
      // (dogfooding). Skip undialable Preferred unless already Connected (peer-id-only).
      if (links->IsConnected(hop.peer_id)) {
        amp_ok = true;
      } else if (auto ma = links->PreferredMultiaddr(hop.peer_id)) {
        amp_ok = CircuitHopMultiaddrIsUdpDialable(*ma);
      }
    }
    if (amp_ok || (amp_hops && amp_hops->HasAny(hop.peer_id))) {
      relay_ids.push_back(hop.peer_id);
    }
  }
  return relay_ids;
}

PeerReachFacts CircuitRendezvousCoordinator::Facts(const std::string& peer_id) const {
  return deps_.reach_facts ? deps_.reach_facts(peer_id) : PeerReachFacts{};
}

std::string CircuitRendezvousCoordinator::StickyRelay() const {
  if (!chosen_circuit_r1_.empty()) {
    return chosen_circuit_r1_;
  }
  return deps_.last_good_relay ? deps_.last_good_relay() : std::string();
}

CircuitRendezvousCoordinator::ParkCount CircuitRendezvousCoordinator::CountParkOnIo(
    const std::unordered_set<std::string>* verifying) const {
  ParkCount count;
  MeshHost* m = mesh();
  auto chat = m ? MeshHostInternal::ChatDeps(*m) : std::nullopt;
  if (!chat) {
    return count;
  }
  const int64_t now = PeerReachRecord::NowMs();
  for (const std::string& seed : BootstrapSeedPeerIds()) {
    const pp::amp::LinkSnapshotEx snap = chat->links.SnapshotByPeerId(seed);
    if (!ParkCountsOn(seed)) {
      continue; // full (and not ours) or draining: it does not park this device
    }
    if (snap.base.phase == pp::amp::PeerLinkPhase::Connected) {
      if (snap.transport != pp::amp::TransportClass::Carrier) {
        ++count.usable;
        if (verifying && verifying->count(seed) > 0) {
          ++count.dials_in_flight; // its verdict may still land it
        } else {
          ++count.connected;
        }
      }
      continue;
    }
    if (snap.base.phase == pp::amp::PeerLinkPhase::Dialing || snap.base.phase == pp::amp::PeerLinkPhase::Handshaking) {
      ++count.dials_in_flight;
    }
    if (chat->links.GetLinkSnapshot(seed).has_endpoint && !ReachHeldDown(Facts(seed), now)) {
      ++count.usable;
    }
  }
  return count;
}

ServiceLoad CircuitRendezvousCoordinator::ParkLoad(const std::string& relay) const {
  MeshHost* m = mesh();
  return m ? m->PeerLoads().Load(relay, MeshService::Park, PeerLoadBook::NowMs()) : ServiceLoad::Unknown;
}

bool CircuitRendezvousCoordinator::ParkCountsOn(const std::string& relay) const {
  const ServiceLoad load = ParkLoad(relay);
  if (load == ServiceLoad::Draining) {
    return false;
  }
  if (load == ServiceLoad::Full) {
    MeshHost* m = mesh();
    return m && MeshHostInternal::AmpCircuitClient(*m) &&
           MeshHostInternal::AmpCircuitClient(*m)->HoldsReservation(relay);
  }
  return true;
}

void CircuitRendezvousCoordinator::ReplaceParkSoon(const std::string& relay, const ServiceLoad load) {
  const int64_t now = PeerReachRecord::NowMs();
  if (now < replace_park_at_ms_) {
    return;
  }
  replace_park_at_ms_ = now + kReplaceParkEveryMs;
  log().info << "circuit rendezvous replace peer=" << LogKey(relay) << " load=" << ServiceLoadWire(load);
  ReserveOnBootstrapSeeds();
}

std::vector<std::string> CircuitRendezvousCoordinator::BootstrapSeedPeerIds() const {
  std::vector<std::string> out;
  for (const auto& hop : deps_.bootstrap_seeds ? deps_.bootstrap_seeds() : std::vector<MeshHopCandidate>{}) {
    if (!hop.peer_id.empty()) {
      out.push_back(hop.peer_id);
    }
  }
  return out;
}

void CircuitRendezvousCoordinator::WarmBootstrapSeedSessions() {
  MeshHost* m = mesh();
  if (!m || !MeshHostInternal::ChatDeps(*m)) {
    return;
  }
  // EnsureAssociation / RegisterEndpoint run on Amp IO (dogfooding: Coordinator vs MeshPump).
  PostIoOrRun(deferred_.Bind([this]() { WarmBootstrapSeedSessionsOnIo(); }));
}

void CircuitRendezvousCoordinator::WarmBootstrapSeedSessionsOnIo() {
  MeshHost* m = mesh();
  auto chat = m ? MeshHostInternal::ChatDeps(*m) : std::nullopt;
  if (!chat) {
    return;
  }
  const auto hops = deps_.bootstrap_seeds ? deps_.bootstrap_seeds() : std::vector<MeshHopCandidate>{};
  // Register public bootstrap MAs; dial at most one cold seed (serial). Parallel EnsureAssociation
  // on both org seed hops + peer Preferred contended on ADP UDP (dogfooding).
  for (const auto& hop : hops) {
    RegisterDialableEndpoint(chat->links, hop);
  }
  const int64_t now = PeerReachRecord::NowMs();
  for (const auto& hop : hops) {
    if (hop.peer_id.empty()) {
      continue;
    }
    if (!chat->links.IsConnected(hop.peer_id) && ReachHeldDown(Facts(hop.peer_id), now)) {
      log().info << "bootstrap warm skip peer=" << logging::LogId(hop.peer_id) << " reason=held-down";
      continue;
    }
    if (!chat->links.GetLinkSnapshot(hop.peer_id).has_endpoint) {
      log().info << "bootstrap warm skip peer=" << logging::LogId(hop.peer_id) << " reason=!endpoint";
      continue;
    }
    if (chat->links.IsConnected(hop.peer_id)) {
      log().info << "bootstrap warm already connected peer=" << logging::LogId(hop.peer_id);
      continue; // still warm remaining seeds (dialer may pick hop2 — seen in dogfooding)
    }
    IChatPeerLinks* links = &chat->links;
    log().info << "bootstrap warm assoc start peer=" << logging::LogId(hop.peer_id) << " (serial)";
    chat->links.EnsureAssociation(hop.peer_id, [this, links, hop](IChatPeerLinks::LinkRoe assoc) {
      if (!assoc) {
        log().warning << "bootstrap warm assoc miss peer=" << logging::LogId(hop.peer_id)
                      << " err=" << assoc.error().message;
        return;
      }
      RegisterDialableEndpoint(*links, hop);
      log().info << "bootstrap warm assoc ok peer=" << logging::LogId(hop.peer_id);
    });
    return; // one cold dial at a time
  }
}

void CircuitRendezvousCoordinator::ReserveOnBootstrapSeeds() {
  MeshHost* m = mesh();
  if (!m || !MeshHostInternal::AmpCircuitClient(*m) || !MeshHostInternal::AmpCircuitClient(*m)->IsStarted()) {
    log().warning << "circuit reserve skipped: amp circuit tunnel not started";
    return;
  }
  if (!MeshHostInternal::ChatDeps(*m)) {
    log().warning << "circuit reserve skipped: no chat deps";
    return;
  }
  // The reserve path registers + associates itself — do not also Warm in the same post (double dial).
  PostIoOrRun(deferred_.Bind([this]() { ReserveOnBootstrapSeedsOnIo(); }));
}

std::vector<MeshHopCandidate> CircuitRendezvousCoordinator::OrderedParkSurface(IChatPeerLinks& links) {
  // H011: the same surface the dialer's CollectDialableCircuitRelayIds uses (not seeds-only) —
  // the dialer's sticky reorder can StartBridge any member, so parking must cover it.
  const auto candidates = RendezvousCandidates();
  const std::string sticky_r1 = StickyRelay();
  if (!sticky_r1.empty()) {
    log().info << "circuit rendezvous park sticky R1=" << sticky_r1;
  }
  std::vector<std::string> surface_ids;
  std::unordered_map<std::string, std::string> ma_by_peer;
  for (const auto& hop : candidates) {
    RegisterDialableEndpoint(links, hop);
    surface_ids.push_back(hop.peer_id);
    if (!hop.multiaddr.empty()) {
      ma_by_peer.emplace(hop.peer_id, hop.multiaddr);
    }
  }
  const auto ordered = OrderRendezvousParkAttempts(
      std::move(surface_ids), sticky_r1, [&](const std::string& peer_id) { return links.IsConnected(peer_id); });
  std::vector<MeshHopCandidate> hops;
  hops.reserve(ordered.size());
  for (const std::string& peer_id : ordered) {
    MeshHopCandidate hop;
    hop.peer_id = peer_id;
    if (auto it = ma_by_peer.find(peer_id); it != ma_by_peer.end()) {
      hop.multiaddr = it->second;
    }
    hops.push_back(std::move(hop));
  }
  return hops;
}

void CircuitRendezvousCoordinator::ReserveOnBootstrapSeedsOnIo() {
  MeshHost* m = mesh();
  auto chat = m ? MeshHostInternal::ChatDeps(*m) : std::nullopt;
  if (!chat || !MeshHostInternal::AmpCircuitClient(*m) || !MeshHostInternal::AmpCircuitClient(*m)->IsStarted()) {
    log().warning << "circuit reserve on-io skipped: tunnel not started";
    return;
  }
  const std::vector<MeshHopCandidate> surface = OrderedParkSurface(chat->links);
  std::vector<ReachCandidate> view;
  view.reserve(surface.size());
  for (const MeshHopCandidate& hop : surface) {
    if (!ParkCountsOn(hop.peer_id)) {
      // Full or draining (docs/PEER_REACH.md § Service load): not parked on for
      // this round. A reservation already held on a draining relay is renewed
      // meanwhile — it still serves until this device parks elsewhere.
      if (MeshHostInternal::AmpCircuitClient(*m)->HoldsReservation(hop.peer_id)) {
        StartReserveOnRelay(hop.peer_id, "circuit reserve (draining)");
      }
      log().info << "circuit rendezvous skip peer=" << logging::LogId(hop.peer_id)
                 << " load=" << ServiceLoadWire(ParkLoad(hop.peer_id)); // log-text: the load of the peer, not its id
      continue;
    }
    view.push_back({hop.peer_id,
                    chat->links.IsConnected(hop.peer_id) && !ReachableOnlyViaCarrier(chat->links, hop.peer_id),
                    Facts(hop.peer_id)});
  }
  OrderColdWalk(view);
  auto park = std::make_shared<ColdPark>();
  park->must_dial = StickyRelay();
  const ReachSelection pick =
      SelectForRole(view, PeerReachRecord::NowMs(), kRendezvousLiveTarget, kReachMaxColdDialsPerRound, park->must_dial);
  log().info << "circuit rendezvous reserve surface=" << surface.size() << " connected=" << pick.connected.size()
             << " cold=" << pick.cold.size() << " held_down=" << pick.down.size()
             << " target=" << kRendezvousLiveTarget;
  // Reserve every Connected relay first (H011), then dial the selected cold ones.
  for (const std::string& relay : pick.connected) {
    StartReserveOnRelay(relay, "circuit reserve");
  }
  park->live = pick.connected.size();
  for (const std::string& relay : pick.cold) {
    auto it =
        std::find_if(surface.begin(), surface.end(), [&](const MeshHopCandidate& hop) { return hop.peer_id == relay; });
    park->hops.push_back(*it);
  }
  ReserveColdSurface(park);
}

void CircuitRendezvousCoordinator::OrderColdWalk(std::vector<ReachCandidate>& view) const {
  // Seeds first (stable): the park waits on them (H010), so the capped cold
  // walk must reach them. Within each, the app's last good relays first — a
  // node that just started dials the relay that worked last before the others
  // — then the ones that said they are open before busy ones.
  const std::vector<std::string> seeds = BootstrapSeedPeerIds();
  const auto seeds_end = std::stable_partition(view.begin(), view.end(), [&seeds](const ReachCandidate& c) {
    return std::find(seeds.begin(), seeds.end(), c.peer_id) != seeds.end();
  });
  const std::vector<std::string> last_good =
      deps_.last_good_relays ? deps_.last_good_relays() : std::vector<std::string>{};
  const auto last_good_rank = [&last_good](const std::string& peer_id) {
    return static_cast<size_t>(std::find(last_good.begin(), last_good.end(), peer_id) - last_good.begin());
  };
  const auto best_first = [this, &last_good_rank](const ReachCandidate& a, const ReachCandidate& b) {
    const size_t rank_a = last_good_rank(a.peer_id);
    const size_t rank_b = last_good_rank(b.peer_id);
    if (rank_a != rank_b) {
      return rank_a < rank_b;
    }
    return ServiceLoadRank(ParkLoad(a.peer_id)) < ServiceLoadRank(ParkLoad(b.peer_id));
  };
  std::stable_sort(view.begin(), seeds_end, best_first);
  std::stable_sort(seeds_end, view.end(), best_first);
}

void CircuitRendezvousCoordinator::ReserveColdSurface(const std::shared_ptr<ColdPark>& park) {
  MeshHost* m = mesh();
  auto chat = m ? MeshHostInternal::ChatDeps(*m) : std::nullopt;
  if (!chat) {
    return;
  }
  for (; park->next < park->hops.size(); ++park->next) {
    const MeshHopCandidate& hop = park->hops[park->next];
    if (park->live >= kRendezvousLiveTarget && hop.peer_id != park->must_dial) {
      log().info << "circuit reserve walk done live=" << park->live;
      return;
    }
    // The walk is staggered: what the surface registered at its start may be gone by now (a job put its book back,
    // the book's key cap dropped it), so the hop is booked again right before it is dialled.
    RegisterDialableEndpoint(chat->links, hop);
    if (!chat->links.GetLinkSnapshot(hop.peer_id).has_endpoint) {
      log().info << "circuit reserve skip peer=" << logging::LogId(hop.peer_id) << " reason=!endpoint";
      continue;
    }
    if (chat->links.IsConnected(hop.peer_id)) {
      StartReserveOnRelay(hop.peer_id, "circuit reserve"); // connected since the walk started
      ++park->live;
      continue;
    }
    IChatPeerLinks* links = &chat->links;
    const size_t index = park->next++;
    log().info << "circuit reserve assoc start peer=" << logging::LogId(hop.peer_id) << " (cold=" << index + 1 << "/"
               << park->hops.size() << " live=" << park->live << ")";
    chat->links.EnsureAssociation(hop.peer_id, deferred_.Bind([this, park, links, hop](IChatPeerLinks::LinkRoe assoc) {
      if (!assoc) {
        log().warning << "circuit reserve assoc miss peer=" << logging::LogId(hop.peer_id)
                      << " err=" << assoc.error().message;
        OnSeedDialMissed(*links, hop);
      } else {
        RegisterDialableEndpoint(*links, hop);
        StartReserveOnRelay(hop.peer_id, "circuit reserve");
        ++park->live;
      }
      ReserveColdSurface(park); // the next one, unless the stagger started it already
    }));
    // Happy Eyeballs: a relay that has not answered by then does not hold up the next one.
    if (auto lane = m->IoLane(); lane && park->next < park->hops.size()) {
      (void)lane->PostAfter(kColdParkStagger, [this, park, started = park->next, alive = deferred_.token(),
                                               snap = deferred_.Snapshot()]() {
        if (pp::Lifetime::Alive(alive, snap) && park->next == started) {
          ReserveColdSurface(park); // nothing moved the walk on since
        }
      });
    }
    return;
  }
}

std::vector<std::shared_ptr<CircuitRendezvousCoordinator::SeedPark>> CircuitRendezvousCoordinator::WaitingParks() {
  std::vector<std::shared_ptr<SeedPark>> waiting;
  std::lock_guard lock(parks_mu_);
  for (const auto& weak : parks_) {
    if (auto park = weak.lock(); park && !park->settled.load(std::memory_order_acquire)) {
      waiting.push_back(std::move(park));
    }
  }
  return waiting;
}

void CircuitRendezvousCoordinator::OnSeedDialMissed(IChatPeerLinks& links, const MeshHopCandidate& hop) {
  // Only seeds: a park waits on them. Any other relay (a contact — maybe the very peer being
  // reached) is never redialed for a park.
  const auto seeds = BootstrapSeedPeerIds();
  if (std::find(seeds.begin(), seeds.end(), hop.peer_id) == seeds.end()) {
    return;
  }
  const std::vector<std::shared_ptr<SeedPark>> waiting = WaitingParks();
  if (waiting.empty()) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  const auto left_ms = [&now](const SeedPark& park) {
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(park.deadline_at - now).count());
  };
  // The record has the miss already (Amp reports a failed dial before answering its waiters).
  const bool may_pass = SeedMissMayPass(Facts(hop.peer_id), PeerReachRecord::NowMs());
  bool redial = false;
  for (const auto& park : waiting) {
    if (may_pass && ShouldRedialSeedForPark(left_ms(*park), park->redials)) {
      ++park->redials;
      redial = true;
    }
  }
  if (redial) {
    log().info << "bootstrap seed park redial peer=" << logging::LogId(hop.peer_id);
    links.ClearDialBackoff(hop.peer_id);  // the miss armed a backoff that would refuse the redial
    RegisterDialableEndpoint(links, hop); // booked again: the first dial's book may be gone by now
    links.EnsureAssociation(hop.peer_id, deferred_.Bind([this, links = &links, hop](IChatPeerLinks::LinkRoe assoc) {
      if (!assoc) {
        log().warning << "bootstrap seed park redial miss peer=" << logging::LogId(hop.peer_id)
                      << " err=" << assoc.error().message;
        OnSeedDialMissed(*links, hop);
        return;
      }
      RegisterDialableEndpoint(*links, hop);
      StartReserveOnRelay(hop.peer_id, "circuit reserve"); // the park's Connected listener settles it
    }));
    return;
  }
  // A seed held down now may leave enough Connected; else answer now instead of at the deadline,
  // unless another seed's dial (the cold walk's, or a redial for it) may still land.
  for (const auto& park : waiting) {
    const ParkCount count = CountParkOnIo(&park->verifying);
    CheckSeedPark(park, /*at_deadline=*/false);
    if (SeedParkCannotLand(count.connected > 0, count.dials_in_flight,
                           may_pass && ShouldRedialSeedForPark(left_ms(*park), park->redials))) {
      log().warning << "bootstrap seed park failed early (no seed reachable after " << park->redials << " redials)";
      FinishSeedPark(park, false);
    }
  }
}

void CircuitRendezvousCoordinator::StartReserveOnRelay(const std::string& relay, const char* label) {
  MeshHost* m = mesh();
  auto chat = m ? MeshHostInternal::ChatDeps(*m) : std::nullopt;
  if (!chat || !MeshHostInternal::AmpCircuitClient(*m) || !MeshHostInternal::AmpCircuitClient(*m)->IsStarted()) {
    return;
  }
  if (ReachableOnlyViaCarrier(chat->links, relay)) {
    log().info << label << " skip peer=" << LogKey(relay) << " reason=carrier-only";
    return;
  }
  const std::string what = label;
  const bool renewal = MeshHostInternal::AmpCircuitClient(*m)->HoldsReservation(relay);
  const auto id = MeshHostInternal::AmpCircuitClient(*m)->StartReserve(
      relay, deferred_.Bind([this, relay, what, renewal](CircuitClientCoordinator::BridgeRoe result) {
        const ServiceLoad load = ParkLoad(relay); // the reply's level, noted by the circuit client
        if (!result) {
          // A deployed org relay may still lack op=reserve (dogfooding: "unsupported op"). A Connected
          // PeerLink alone is enough for peer-id-only ServeDial — log and keep the link.
          log().warning << what << " miss peer=" << LogKey(relay) << " err=" << result.error().message
                        << " load=" << ServiceLoadWire(load);
          if (ServiceLoadRefusesNew(load)) {
            ReplaceParkSoon(relay, load);
          }
          return;
        }
        log().info << what << " ok peer=" << LogKey(relay) << " load=" << ServiceLoadWire(load);
        if (load == ServiceLoad::Draining) {
          ReplaceParkSoon(relay, load);
        }
        if (!renewal && deps_.on_parked) {
          deps_.on_parked(relay);
        }
      }),
      kParkReserveHoldMs);
  if (!id) {
    log().warning << what << " StartReserve rejected peer=" << LogKey(relay);
    return;
  }
  log().info << what << " started peer=" << LogKey(relay);
}

void CircuitRendezvousCoordinator::PreferLateReserve(const std::string& relay_peer_id) {
  if (relay_peer_id.empty()) {
    return;
  }
  if (!OnSurface(relay_peer_id)) {
    log().info << "circuit late-reserve skip peer=" << logging::LogId(relay_peer_id) << " reason=not_on_surface";
    return;
  }
  NoteChosenRelay(relay_peer_id);
  MeshHost* m = mesh();
  if (!m || !MeshHostInternal::AmpCircuitClient(*m) || !MeshHostInternal::AmpCircuitClient(*m)->IsStarted() ||
      !MeshHostInternal::ChatDeps(*m)) {
    log().warning << "circuit late-reserve skipped: tunnel not started peer=" << logging::LogId(relay_peer_id);
    return;
  }
  PostIoOrRun(deferred_.Bind([this, relay_peer_id]() { PreferLateReserveOnIo(relay_peer_id); }));
}

void CircuitRendezvousCoordinator::PreferLateReserveOnIo(const std::string& relay_peer_id) {
  MeshHost* m = mesh();
  auto chat = m ? MeshHostInternal::ChatDeps(*m) : std::nullopt;
  if (!chat || relay_peer_id.empty() || !MeshHostInternal::AmpCircuitClient(*m) ||
      !MeshHostInternal::AmpCircuitClient(*m)->IsStarted()) {
    return;
  }
  // Only a relay on the surface (the host's relay list, as it is now): register its dialable MA when it has one.
  const auto surface = RendezvousCandidates();
  const auto hop = std::find_if(surface.begin(), surface.end(),
                                [&](const MeshHopCandidate& candidate) { return candidate.peer_id == relay_peer_id; });
  if (hop == surface.end()) {
    log().info << "circuit late-reserve skip peer=" << logging::LogId(relay_peer_id) << " reason=not_on_surface";
    return;
  }
  RegisterDialableEndpoint(chat->links, *hop);
  if (!chat->links.GetLinkSnapshot(relay_peer_id).has_endpoint) {
    log().warning << "circuit late-reserve skip peer=" << logging::LogId(relay_peer_id) << " reason=!endpoint";
    return;
  }
  if (chat->links.IsConnected(relay_peer_id)) {
    StartReserveOnRelay(relay_peer_id, "circuit late-reserve");
    return;
  }
  log().info << "circuit late-reserve assoc start peer=" << logging::LogId(relay_peer_id);
  chat->links.EnsureAssociation(relay_peer_id, deferred_.Bind([this, relay_peer_id](IChatPeerLinks::LinkRoe assoc) {
    if (!assoc) {
      log().warning << "circuit late-reserve assoc miss peer=" << logging::LogId(relay_peer_id)
                    << " err=" << assoc.error().message;
      return;
    }
    StartReserveOnRelay(relay_peer_id, "circuit late-reserve");
  }));
}

void CircuitRendezvousCoordinator::EnsureBootstrapSeedParkedAsync(std::function<void(bool parked)> on_done,
                                                                  const int timeout_ms) {
  if (!on_done) {
    return;
  }
  ReserveOnBootstrapSeeds();
  MeshHost* m = mesh();
  auto lane = m ? m->IoLane() : nullptr;
  if (!m || !MeshHostInternal::ChatDeps(*m) || !lane) {
    on_done(false);
    return;
  }
  auto park = std::make_shared<SeedPark>();
  park->runtime = &MeshHostInternal::Amp(*m)->Runtime();
  park->lane = lane;
  park->on_done = std::move(on_done);
  park->deadline_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 12000);
  const auto ids = BootstrapSeedPeerIds();
  if (ids.empty()) {
    log().warning << "bootstrap seed park timeout (no seed PeerIds)";
    FinishSeedPark(park, false);
    return;
  }
  const std::unordered_set<std::string> seed_ids(ids.begin(), ids.end());
  {
    std::lock_guard lock(parks_mu_);
    std::erase_if(parks_, [](const std::weak_ptr<SeedPark>& weak) { return weak.expired(); });
    parks_.push_back(park);
  }
  // On the lane, after the reserve posted above: the listener, then the first check, which settles at once when enough
  // seeds are Connected already, or when the record holds every one down. The calls owner asks for this: adding the
  // listener from here waited for the lane's turn. One task, so no connect falls between the two; a
  // park that settled before it ran (its deadline) adds none.
  PostIoOrRun(deferred_.Bind([this, park, seed_ids]() {
    if (park->settled.load(std::memory_order_acquire)) {
      return;
    }
    park->listener_id.store(
        park->runtime->AddPeerConnectedListener(deferred_.Bind([this, park, seed_ids](const std::string& peer_id) {
          if (seed_ids.count(peer_id) > 0) {
            PostIoOrRun(deferred_.Bind([this, park]() { CheckSeedPark(park, /*at_deadline=*/false); }));
          }
        })));
    CheckSeedPark(park, /*at_deadline=*/false);
  }));
  // The deadline always answers: on the lane while the mesh runs; Invalidate (mesh stop) abandons
  // the park with `false` instead of checking links that may be gone.
  park->deadline_timer = lane->PostAfter(std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 12000),
                                         [this, park, alive = deferred_.token(), snap = deferred_.Snapshot()]() {
                                           if (!pp::Lifetime::Alive(alive, snap)) {
                                             AbandonSeedPark(park);
                                             return;
                                           }
                                           CheckSeedPark(park, /*at_deadline=*/true);
                                         });
}

void CircuitRendezvousCoordinator::AbandonSeedPark(const std::shared_ptr<SeedPark>& park) {
  if (park->settled.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  park->listener_id.store(0); // the mesh's links (and their listeners) went with the stop
  park->on_done(false);
}

void CircuitRendezvousCoordinator::VerifyParkSeedsOnIo(const std::shared_ptr<SeedPark>& park) {
  park->verify_started = true;
  MeshHost* m = mesh();
  auto chat = m ? MeshHostInternal::ChatDeps(*m) : std::nullopt;
  if (!chat) {
    return;
  }
  for (const std::string& seed : BootstrapSeedPeerIds()) {
    const pp::amp::LinkSnapshotEx snap = chat->links.SnapshotByPeerId(seed);
    if (snap.base.phase != pp::amp::PeerLinkPhase::Connected || snap.transport == pp::amp::TransportClass::Carrier) {
      continue;
    }
    park->verifying.insert(seed);
    // The answer comes on the IO strand; a seed that does not answer is evicted (the record marks it
    // down first) and the park finds one seed fewer.
    chat->links.VerifyLink(seed, kSeedHeardWithin, deferred_.Bind([this, park, seed](bool alive) {
      PostIoOrRun(deferred_.Bind([this, park, seed, alive]() {
        park->verifying.erase(seed);
        if (!alive) {
          log().warning << "bootstrap seed park: seed did not answer a probe peer=" << LogKey(seed);
        }
        CheckSeedPark(park, /*at_deadline=*/false);
      }));
    }));
  }
}

void CircuitRendezvousCoordinator::CheckSeedPark(const std::shared_ptr<SeedPark>& park, bool at_deadline) {
  if (park->settled.load(std::memory_order_acquire)) {
    return;
  }
  if (!park->verify_started) {
    VerifyParkSeedsOnIo(park);
  }
  const ParkCount count = CountParkOnIo(&park->verifying);
  if (count.usable == 0) {
    log().warning << "bootstrap seed park failed at once (no seed usable: held down or no endpoint)";
    FinishSeedPark(park, false);
    return;
  }
  const bool enough = count.connected >= SeedParkNeeds(count.usable);
  switch (DecideSeedParkStep(enough, count.connected > 0, at_deadline, park->grace_timer.load() != 0)) {
    case SeedParkStep::SettleOk:
      if (enough) {
        log().info << "bootstrap seed park ok (connected=" << count.connected << " of usable=" << count.usable << ")";
      } else {
        log().info << "bootstrap seed park ok (partial — ≥1 Connected after grace / deadline)";
      }
      FinishSeedPark(park, true);
      return;
    case SeedParkStep::SettleFail:
      log().warning << "bootstrap seed park timeout (no Connected relay)";
      FinishSeedPark(park, false);
      return;
    case SeedParkStep::ArmGrace: {
      const uint64_t timer =
          park->lane->PostAfter(kSeedParkGrace, [this, park, alive = deferred_.token(), snap = deferred_.Snapshot()]() {
            if (!pp::Lifetime::Alive(alive, snap)) {
              AbandonSeedPark(park);
              return;
            }
            CheckSeedPark(park, /*at_deadline=*/true);
          });
      uint64_t expected = 0;
      if (!park->grace_timer.compare_exchange_strong(expected, timer) && timer != 0) {
        park->lane->CancelTimer(timer); // raced another check: one grace is enough
      }
      return;
    }
    case SeedParkStep::Wait:
      return;
  }
}

void CircuitRendezvousCoordinator::FinishSeedPark(const std::shared_ptr<SeedPark>& park, bool parked) {
  if (park->settled.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  if (const auto id = park->listener_id.exchange(0); id != 0) {
    park->runtime->RemovePeerConnectedListener(id);
  }
  if (const auto timer = park->deadline_timer.exchange(0); timer != 0) {
    park->lane->CancelTimer(timer);
  }
  if (const auto timer = park->grace_timer.exchange(0); timer != 0) {
    park->lane->CancelTimer(timer);
  }
  park->on_done(parked);
}

void CircuitRendezvousCoordinator::InstallReparkListener() {
  RemoveReparkListener();
  MeshHost* m = mesh();
  if (!m || !MeshHostInternal::Amp(*m) || !MeshHostInternal::AmpCircuitClient(*m) ||
      !MeshHostInternal::AmpCircuitClient(*m)->IsStarted()) {
    return;
  }
  repark_listener_id_ = MeshHostInternal::Amp(*m)->Runtime().AddPeerConnectedListener(
      deferred_.Bind([this](const std::string& peer_id) { OnRendezvousPeerReconnected(peer_id); }));
  log().info << "circuit rendezvous re-park listener armed";
}

void CircuitRendezvousCoordinator::RemoveReparkListener() {
  if (repark_listener_id_ == 0) {
    return;
  }
  if (MeshHost* m = mesh(); m && MeshHostInternal::Amp(*m)) {
    MeshHostInternal::Amp(*m)->Runtime().RemovePeerConnectedListener(repark_listener_id_);
  }
  repark_listener_id_ = 0;
}

void CircuitRendezvousCoordinator::OnRendezvousPeerReconnected(const std::string& peer_id) {
  MeshHost* m = mesh();
  if (peer_id.empty() || !m || !MeshHostInternal::AmpCircuitClient(*m) ||
      !MeshHostInternal::AmpCircuitClient(*m)->IsStarted()) {
    return;
  }
  const auto surface = RendezvousCandidates();
  if (std::none_of(surface.begin(), surface.end(),
                   [&](const MeshHopCandidate& hop) { return hop.peer_id == peer_id; })) {
    return;
  }
  if (deps_.wants_park && !deps_.wants_park()) {
    return; // reachable without relays: no reservation to keep
  }
  log().info << "circuit rendezvous re-park on reconnect peer=" << logging::LogId(peer_id);
  PreferLateReserveOnIo(peer_id);
}

void CircuitRendezvousCoordinator::PostIoOrRun(std::function<void()> task) const {
  MeshHost* m = mesh();
  auto chat = m ? MeshHostInternal::ChatDeps(*m) : std::nullopt;
  if (chat && chat->io.post_io) {
    chat->io.post_io(std::move(task));
  } else {
    task();
  }
}

} // namespace pp::mesh
