#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/reach/PeerSessionDialRegistry.h"
#include "mesh/host/MeshHostInternal.h"
#include "mesh/l4/media_relay/serve/MediaRelayServer.h"

#include "mesh/connectivity/MeshPort.h"

#include "mesh/reach/PeerReachSelect.h"
#include "mesh/reach/DialCut.h"

#include "mesh/reach/AmpCircuitHopReach.h"
#include "mesh/reachability/punch/AmpPunchCoordinator.h"
#include "mesh/reachability/Reachability.h"
#include "mesh/reachability/ReachabilityEngine.h"
#include "mesh/dht/DhtRecordCodec.h"
#include "mesh/types/RelayNames.h"
#include "common/LogText.h"
#include "amp/link/AdpMultiaddr.h"
#include "mesh/shared/LogKey.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cassert>
#include <utility>
#include <chrono>
namespace pp::mesh {
namespace {

/** A serving host parks on relays only while its verdict needs them (HR004): not when direct or mapped. */
bool NeedsRelayPark(const ReachPath path) {
  return path == ReachPath::Unreachable || path == ReachPath::Relayed;
}

std::string PeerIdFromListenMultiaddr(const std::string& ma) {
  const auto p2p_pos = ma.rfind("/p2p/");
  if (p2p_pos == std::string::npos) {
    return {};
  }
  std::string peer_id = ma.substr(p2p_pos + 5);
  if (const auto slash = peer_id.find('/'); slash != std::string::npos) {
    peer_id.resize(slash);
  }
  return peer_id;
}

logging::Logger& PeerReachLog() {
  static logging::Logger logger = logging::getLogger("PeerReach");
  return logger;
}

/** Amp's dial book keeps at most this many addresses a key, and drops those past it. */
constexpr size_t kMaxDialAddressesPerKey = 16;

/** The mesh's own addrs (advertised, punch candidates) change without notice: re-read. */
constexpr std::chrono::milliseconds kLocalViewRefresh{5000};
/** RunOnceDialClosed: how often a closing dial is looked at again, and how long it is waited for at most. */
constexpr std::chrono::milliseconds kDialCloseRecheck{10};
constexpr std::chrono::milliseconds kDialCloseWaitAtMost{200};
/** A parked home host parks again this often: each relay holds its lease 30 s (docs/PEER_REACH.md § 1.3). */
constexpr std::chrono::milliseconds kHomeParkEvery{10000};

/** A lookup its wiring outlived: no address learned. */
void AnswerNotKnown(std::function<void(MeshConnectivity::PeerLookUp)>& done) {
  done(MeshConnectivity::PeerLookUp{});
}

/** A punch, registration or reach its wiring outlived. */
void AnswerPunchStopped(std::function<void(Roe<void>)>& done) {
  done(Error("amp punch unavailable: the mesh stopped"));
}

void AnswerNotRegistered(std::function<void(const std::string&)>& done) {
  done(std::string());
}

void AnswerReachStopped(CircuitReachDone& done) {
  done(CircuitReachFailure::Of(CircuitReachErr::Unavailable, "the mesh stopped"));
}

/** `a` and `b` are at the same IP and port (an IPv4 address carried in IPv6 read as that IPv4 address). */
bool SameEndpoint(const std::string& a, const std::string& b) {
  const auto pa = pp::amp::ParseAdpMultiaddr(a);
  const auto pb = pp::amp::ParseAdpMultiaddr(b);
  return pa && pb && !pa->IsHostname() && !pb->IsHostname() && Unmapped(pa->endpoint) == Unmapped(pb->endpoint);
}

/**
 * On the io lane: the record the DHT holds for `peer` (its own, signed) names an address this host's dials of it went
 * to and failed at (PeerReachFacts::dial_tried), proved for it or not.
 */
bool HeldRecordNamesTried(MeshHost* m, const std::string& peer, const PeerReachFacts& facts) {
  AmpDhtProtocol* dht = m ? MeshHostInternal::AmpDht(*m) : nullptr;
  if (facts.dial_tried.empty() || !dht || !dht->IsStarted()) {
    return false;
  }
  const std::optional<PeerRoutingRecord> held = dht->LocalRecord(peer);
  return held && std::any_of(held->multiaddrs.begin(), held->multiaddrs.end(), [&](const std::string& named) {
           return std::any_of(facts.dial_tried.begin(), facts.dial_tried.end(),
                              [&](const PeerReachFacts::Tried& t) { return SameEndpoint(t.address, named); });
         });
}

/**
 * A peer's listen address in a LAN range no peer is dialled at: link-local 169.254.0.0/16 and the virtual bridge
 * network 192.168.122.0/24. Judged by the address as parsed: an IPv4 address carried in IPv6 (::ffff:a.b.c.d) is
 * judged as that IPv4 address. An address the dial book does not parse (another wire version, not ADP) is judged by
 * its IPv4 host.
 */
bool IsUndialableLanListenAddress(const std::string& ma) {
  const auto parsed = pp::amp::ParseAdpMultiaddr(ma);
  if (!parsed) {
    return IsLikelyUndialableLanIpv4(IpHostFromMultiaddrPrefix(ma));
  }
  if (parsed->IsHostname()) {
    return false;
  }
  const auto& a = parsed->endpoint.addr;
  std::size_t at = 0;
  if (parsed->endpoint.family == pp::adp::IpEndpoint::Family::V6) {
    const bool mapped =
        std::all_of(a.begin(), a.begin() + 10, [](uint8_t b) { return b == 0; }) && a[10] == 0xff && a[11] == 0xff;
    if (!mapped) {
      return false;
    }
    at = 12;
  }
  return (a[at] == 169 && a[at + 1] == 254) || (a[at] == 192 && a[at + 1] == 168 && a[at + 2] == 122);
}

} // namespace

MeshConnectivity::MeshConnectivity() {
  redirectLogger("MeshConnectivity");
  // Never closed: unwired, a call answers by itself.
  lookups_.Open();
  punches_.Open();
  registrations_.Open();
  reaches_.Open();
}

MeshConnectivity::~MeshConnectivity() {
  self_.CloseAndWait(); // no posted task runs against an object being destroyed, nor one posted as it goes
  Clear();
}

// --- where its state lives -------------------------------------------------------------------------

std::shared_ptr<pp::SerialExecutor> MeshConnectivity::StateLane() const {
  std::lock_guard lock(lane_mu_);
  return lane_;
}

void MeshConnectivity::SetStateLane(std::shared_ptr<pp::SerialExecutor> lane) {
  std::lock_guard lock(lane_mu_);
  lane_ = std::move(lane);
}

bool MeshConnectivity::OnStateLane() const {
  const auto lane = StateLane();
  return lane ? lane->RunsTasksOnCurrentThread() : true; // unwired: the edge's caller
}

void MeshConnectivity::RunEdge(const std::function<void()>& task) {
  std::lock_guard edge(edge_mu_);
  if (auto lane = StateLane()) {
    lane->RunAndWait(task);
  } else {
    task();
  }
}

void MeshConnectivity::Post(std::function<void()> task) {
  const auto post_on = [this](const std::shared_ptr<pp::SerialExecutor>& lane, std::function<void()> work) {
    lane->Post(self_.Bind([this, lane, work = std::move(work)]() {
      if (StateLane() == lane) {
        work(); // else the mesh it ran on is gone: so is the state it would touch
      }
    }));
  };
  if (auto lane = StateLane()) {
    post_on(lane, std::move(task));
    return;
  }
  std::lock_guard edge(edge_mu_); // unwired: run it as an edge (a Wire may be under way)
  if (auto lane = StateLane()) {
    post_on(lane, std::move(task));
  } else {
    task();
  }
}

// --- edges ---------------------------------------------------------------------------------------

void MeshConnectivity::SetDeps(MeshConnectivityDeps deps) {
  RunEdge([&]() {
    deps_ = std::move(deps);
    // The IO side (punch walk, rendezvous) reads the owner's policy snapshot, never the providers.
    // What the record says about a peer, on the current network (rendezvous and punch read it).
    auto reach_facts = [mesh = deps_.mesh, record = reach_record_](const std::string& peer_id) {
      MeshHost* m = mesh ? mesh() : nullptr;
      return record->Facts(peer_id, m ? m->NetworkChangeGeneration() : 0);
    };
    punch_.SetDeps({deps_.mesh, [this]() { return HopPolicy()->Introducers(); }, reach_facts});
    CircuitRendezvousDeps rendezvous;
    rendezvous.mesh = deps_.mesh;
    rendezvous.rendezvous_candidates = [this]() { return HopPolicy()->Rendezvous(); };
    rendezvous.bootstrap_seeds = [this]() { return HopPolicy()->Seeds(); };
    rendezvous.last_good_relay = [this]() {
      ICircuitHopReach* reach = CircuitReach();
      return reach ? reach->LastGoodRelayPeerKey() : std::string();
    };
    rendezvous.last_good_relays = [this]() { return HopPolicy()->last_good_relays; };
    rendezvous.reach_facts = reach_facts;
    rendezvous.on_parked = [this](const std::string& relay_peer_id) {
      if (on_relay_parked_) {
        on_relay_parked_(relay_peer_id);
      }
    };
    // A host that climbs reach owns its park (KeepHomeParkedOnLane); a reconnect re-parks it only while it may need
    // one: before its first verdict, and while unreachable or relayed. Not once direct or mapped. Before the verdict
    // the reservation also keeps the seed link the climb asks through alive (lab M1, M2).
    rendezvous.wants_park = [mesh = deps_.mesh]() {
      MeshHost* m = mesh ? mesh() : nullptr;
      if (!m || !MeshHostInternal::ClimbsReach(*m)) {
        return true;
      }
      const ReachPath path = MeshHostInternal::Reachability(*m).Snapshot().verdict.path;
      return path == ReachPath::Unknown || NeedsRelayPark(path);
    };
    rendezvous_.SetDeps(std::move(rendezvous));
  });
}

void MeshConnectivity::SetSignalingPunch(SignalingPunchFn punch) {
  RunEdge([&]() { punch_.SetSignalingPunch(std::move(punch)); });
}

void MeshConnectivity::SetOnRelayChosen(std::function<void(const std::string&)> callback) {
  RunEdge([&]() { on_relay_chosen_ = std::move(callback); });
}

void MeshConnectivity::SetOnRelayParked(std::function<void(const std::string&)> callback) {
  RunEdge([&]() { on_relay_parked_ = std::move(callback); });
}

// --- wiring ---------------------------------------------------------------------------------------

void MeshConnectivity::Wire() {
  std::lock_guard edge(edge_mu_);
  MeshHost* m = mesh();
  // From now on the state lives on this mesh's io lane (docs/THREADING.md).
  auto lane = m ? m->IoLane() : nullptr;
  if (auto old = StateLane(); old && old != lane) {
    std::vector<std::shared_ptr<MeshPort>> detached;
    old->RunAndWait([&]() { // rewired onto another mesh unreset
      deferred_.Invalidate();
      detached = DetachPorts(); // their reach lives on the old lane
      AnswerPending();          // so did their callbacks
    });
    DrainReads(detached); // the old mesh may stop next: its ports' reads end first
  }
  SetStateLane(lane);
  RunEdge([&]() {
    DetachPorts(); // the circuit reach and the registry's links are replaced below
    MeshIoContext io;
    if (auto chat = m ? MeshHostInternal::ChatDeps(*m) : std::nullopt) {
      io = chat->io;
    }
    objects_.Invalidate(); // rewire replaces the objects earlier ports point at
    wired_ = true;
    work_ = m ? m->Executors().work : nullptr;
    RefreshLocalViewOnLane();
    ArmLocalViewRefresh();
    WireDialRegistry(m, io);
    WireCircuitHopReach(m, io);
    if (CircuitClientCoordinator* circuit = m ? MeshHostInternal::AmpCircuitClient(*m) : nullptr) {
      // A callee advertises the view's parked relays in its answer (H013): republish as they change,
      // not only on the periodic refresh.
      circuit->SetOnParkedChanged(deferred_.Bind([this]() { RefreshLocalView(); }));
    }
    if (MediaRelayServer* media_relay = m ? MeshHostInternal::AmpMediaRelayServer(*m) : nullptr) {
      // Whether this host serves the media relay: republished as it is turned on or off.
      media_relay->SetOnServeChanged(deferred_.Bind([this]() { RefreshLocalView(); }));
    }
    WireReachRecord(m);
    rendezvous_.InstallReparkListener();
    if (m) {
      // The socket came back on another port: the view names it before anyone told of the move reads it (on the lane).
      MeshHostInternal::SetOnAddressesMoved(*m, deferred_.Bind([this]() { RefreshLocalViewOnLane(); }));
    }
  });
}

uint64_t MeshConnectivity::NetworkGeneration() const {
  MeshHost* m = mesh();
  return m ? m->NetworkChangeGeneration() : 0;
}

PeerReachFacts MeshConnectivity::ReachFacts(const std::string& peer_id) const {
  return reach_record_->Facts(peer_id, NetworkGeneration());
}

std::shared_ptr<void> MeshConnectivity::WatchDialMiss(const std::string& peer_id, std::function<void()> on_missed) {
  if (peer_id.empty() || !on_missed) {
    return nullptr;
  }
  auto watch = std::make_shared<std::function<void()>>(std::move(on_missed));
  std::lock_guard lock(dial_miss_watchers_->mu);
  auto& by_peer = dial_miss_watchers_->by_peer;
  std::erase_if(by_peer, [](const auto& entry) { return entry.second.expired(); });
  by_peer.emplace(peer_id, watch);
  return watch;
}

std::vector<std::shared_ptr<std::function<void()>>> MeshConnectivity::DialMissWatchers::Take(
    const std::string& peer_id) {
  std::vector<std::shared_ptr<std::function<void()>>> live;
  std::lock_guard lock(mu);
  const auto [first, last] = by_peer.equal_range(peer_id);
  for (auto it = first; it != last; ++it) {
    if (auto watch = it->second.lock()) {
      live.push_back(std::move(watch));
    }
  }
  by_peer.erase(first, last);
  return live;
}

std::vector<std::string> MeshConnectivity::ChoosePeers(const std::vector<std::string>& candidates,
                                                       const size_t max) const {
  MeshHost* m = mesh();
  auto chat = m ? MeshHostInternal::ChatDeps(*m) : std::nullopt;
  const uint64_t gen = NetworkGeneration();
  std::vector<ReachCandidate> view;
  view.reserve(candidates.size());
  for (const std::string& id : candidates) {
    // Published (no wait for the lane's turn off it).
    view.push_back({id, chat && chat->links.PublishedIsConnected(id), reach_record_->Facts(id, gen)});
  }
  return ChooseForJob(view, PeerReachRecord::NowMs(), max);
}

void MeshConnectivity::WireReachRecord(MeshHost* m) {
  pp::amp::AmpStack* amp = m ? MeshHostInternal::Amp(*m) : nullptr;
  if (!amp || reach_record_amp_ == amp) {
    return;
  }
  reach_record_amp_ = amp;
  // The listener dies with this Amp stack; it holds the record (not this) and the host, which owns
  // the stack. Link events arrive on the io lane.
  (void)amp->Runtime().AddLinkEventListener([record = reach_record_, watchers = dial_miss_watchers_,
                                             m](const pp::amp::LinkEvent& event) {
    const std::string peer = !event.peer_id.empty() ? event.peer_id : event.dial_key;
    const uint64_t gen = m->NetworkChangeGeneration();
    const PeerReachState before = record->Facts(peer, gen).state;
    // A dial that failed at a proved address: one the record took, or one it did not take only because nobody outside
    // was heard (WatchDialMiss).
    const auto missed = [&record] {
      const PeerReachRecordStats stats = record->Stats();
      return stats.failures_taken + stats.failures_not_taken_nobody_heard;
    };
    const uint64_t missed_before = missed();
    // Or a failed dial just closed (its last attempt told) at an address the record held names, proved or not: the
    // record says whose dial that was, whatever identity answered the attempt.
    const std::optional<std::string> closed = record->OnLinkEvent(event, PeerReachRecord::NowMs(), gen);
    if (event.kind == pp::amp::LinkEvent::Kind::DialFailed && missed() > missed_before) {
      for (const auto& told : watchers->Take(peer)) {
        (*told)();
      }
    }
    if (closed && HeldRecordNamesTried(m, *closed, record->Facts(*closed, gen))) {
      for (const auto& told : watchers->Take(*closed)) {
        (*told)();
      }
    }
    const PeerReachFacts after = record->Facts(peer, gen);
    if (after.state != before && (after.state == PeerReachState::Down || before == PeerReachState::Down)) {
      PeerReachLog().info << "peer " << LogKey(peer) << " " << PeerReachStateName(before) << "->"
                          << PeerReachStateName(after.state) << " failure="
                          << PeerReachFailureName(after.last_failure); // log-text: a dial key, through LogId in LogKey
    }
  });
}

std::vector<MeshHopCandidate> MeshHopPolicy::WithRole(const uint32_t role) const {
  std::vector<MeshHopCandidate> out;
  for (const MeshHopCandidate& candidate : candidates) {
    if ((candidate.roles & role) != 0) {
      out.push_back(candidate);
    }
  }
  return out;
}

MeshPunchIntroducers MeshHopPolicy::Introducers() const {
  MeshPunchIntroducers out;
  for (const MeshHopCandidate& candidate : candidates) {
    if ((candidate.roles & kReachRoleIntroducer) == 0 || candidate.peer_id.empty()) {
      continue;
    }
    (candidate.affinity == MeshHopAffinity::Contact ? out.contact_peer_ids : out.seed_peer_ids)
        .push_back(candidate.peer_id);
  }
  return out;
}

void MeshConnectivity::SetHopPolicy(MeshHopPolicy policy) {
  auto published = std::make_shared<const MeshHopPolicy>(std::move(policy));
  std::lock_guard lock(hop_policy_mu_);
  hop_policy_ = std::move(published);
}

void MeshConnectivity::RefreshLocalView() {
  Post([this]() { RefreshLocalViewOnLane(); });
}

std::shared_ptr<const MeshHopPolicy> MeshConnectivity::HopPolicy() const {
  std::lock_guard lock(hop_policy_mu_);
  return hop_policy_;
}

std::shared_ptr<const MeshLocalView> MeshConnectivity::LocalView() const {
  std::lock_guard lock(local_view_mu_);
  return local_view_;
}

void MeshConnectivity::PublishLocalView(MeshLocalView view) {
  auto published = std::make_shared<const MeshLocalView>(std::move(view));
  std::lock_guard lock(local_view_mu_);
  local_view_ = std::move(published);
}

void MeshConnectivity::SignalingPunchBurstAsync(std::vector<std::string> peer_addrs, const int window_ms,
                                                std::function<void(Roe<void>)> on_done) {
  auto pending = punches_.Hold(std::move(on_done), AnswerPunchStopped);
  if (!pending) {
    return; // the registry never closes; answered at once if it did
  }
  Post([this, peer_addrs = std::move(peer_addrs), window_ms, pending]() mutable {
    MeshHost* m = wired_ ? mesh() : nullptr;
    AmpPunchCoordinator* punch = m ? MeshHostInternal::AmpPunch(*m) : nullptr;
    if (!punch || !punch->IsStarted()) {
      (void)pending->Answer(Roe<void>(Error("amp punch unavailable")));
      return;
    }
    punch->TrySignalingPunchBurstAsync(
        peer_addrs,
        [pending](AmpPunchCoordinator::PunchRoe punched) {
          if (punched && punched->ok) {
            (void)pending->Answer(Roe<void>());
            return;
          }
          const std::string err = !punched
                                      ? punched.error().message
                                      : (punched->error.empty() ? std::string("punch burst failed") : punched->error);
          (void)pending->Answer(Roe<void>(Error(err)));
        },
        window_ms);
  });
}

void MeshConnectivity::RefreshLocalViewOnLane() {
  assert(OnStateLane());
  if (!wired_) {
    return; // unwired: the mesh may be going away
  }
  // What media consumers on other owners read instead of the MeshHost.
  MeshLocalView view;
  if (MeshHost* m = mesh(); m && MeshHostInternal::Amp(*m)) {
    view.amp_up = true;
    view.local_peer_id = MeshHostInternal::Amp(*m)->LocalPeerId();
    view.amp_listen_multiaddr = m->AmpListenMultiaddr();
    view.advertised_listen_multiaddrs = m->AdvertisedListenMultiaddrs();
    if (const MediaRelayServer* media_relay = MeshHostInternal::AmpMediaRelayServer(*m)) {
      view.media_relay_started = media_relay->IsStarted();
      view.media_relay_serving = view.media_relay_started && media_relay->ServeInbound();
    }
    if (AmpPunchCoordinator* punch = MeshHostInternal::AmpPunch(*m)) {
      view.punch_started = punch->IsStarted();
      view.punch_candidate_addrs = punch->LocalCandidateAddrs();
    }
    if (CircuitClientCoordinator* circuit = MeshHostInternal::AmpCircuitClient(*m)) {
      view.parked_relays = circuit->ParkedRelays();
    }
    KeepHomeParkedOnLane(*m, view.parked_relays);
  }
  PublishLocalView(std::move(view));
}

void MeshConnectivity::KeepHomeParkedOnLane(MeshHost& m, const std::vector<std::string>& parked) {
  CircuitClientCoordinator* circuit = MeshHostInternal::AmpCircuitClient(m);
  if (!MeshHostInternal::ClimbsReach(m) || !circuit || !circuit->IsStarted()) {
    return; // not a serving host (parking is its owner's, around calls), or no circuit client to park with
  }
  ReachabilityEngine& reach = MeshHostInternal::Reachability(m);
  const ReachPath path = reach.Snapshot().verdict.path;
  if (!NeedsRelayPark(path)) {
    home_park_asked_ = false; // direct or mapped (or not climbed yet): no park of its own
    reach.SetRelayPark({});
    return;
  }
  const std::string self = MeshHostInternal::Amp(m) ? MeshHostInternal::Amp(m)->LocalPeerId() : std::string{};
  // `tried`: a park was asked a round ago and none holds — no node would have it (`no_public_node`).
  reach.SetRelayPark({NamedRelays(parked, self), home_park_asked_});
  const auto now = std::chrono::steady_clock::now();
  if (home_park_asked_ && now - home_parked_at_ < kHomeParkEvery) {
    return;
  }
  home_parked_at_ = now;
  home_park_asked_ = true;
  rendezvous_.ReserveOnBootstrapSeeds(); // two live relays, the leases renewed
}

void MeshConnectivity::ArmLocalViewRefresh() {
  const auto lane = StateLane();
  if (local_view_timer_ != 0 && lane) {
    lane->CancelTimer(std::exchange(local_view_timer_, 0));
  }
  if (!lane) {
    return; // no mesh, nothing to view
  }
  local_view_timer_ = lane->PostAfter(kLocalViewRefresh, deferred_.Bind([this]() {
    local_view_timer_ = 0;
    RefreshLocalViewOnLane();
    ArmLocalViewRefresh();
  }));
}

void MeshConnectivity::WireDialRegistry(MeshHost* m, const MeshIoContext& io) {
  // Keep the dial registry stable across the mobile's call-scoped listen sync — recreating mid-call drops answerer
  // state.
  if (!dial_registry_) {
    dial_registry_ = std::make_unique<PeerSessionDialRegistry>();
  }
  // Amp links whenever Amp runs (its own need; not gated on any L4 client being started).
  auto chat = m ? MeshHostInternal::ChatDeps(*m) : std::nullopt;
  dial_registry_->SetAmpLinks(chat ? &chat->links : nullptr);
  dial_registry_->SetAmpCircuitHops(chat && MeshHostInternal::AmpCircuitHops(*m) ? MeshHostInternal::AmpCircuitHops(*m)
                                                                                 : nullptr);
  dial_registry_->SetPostIo(io.post_io);
  dial_registry_->SetPostAfter(io.post_after);
  // The host's audience, read live: a reach built over this registry (the port's, a product's) keeps it.
  dial_registry_->SetAllowsDirect(m ? std::function<bool(const std::string&)>([m](const std::string& peer_id) {
    return MeshHostInternal::AllowsDirect(*m, peer_id);
  })
                                    : std::function<bool(const std::string&)>());
}

void MeshConnectivity::WireCircuitHopReach(MeshHost* m, const MeshIoContext& io) {
  // Circuit reach needs a started circuit client and the hop registry — nothing else.
  const bool use_amp_circuit = m && MeshHostInternal::Amp(*m) && MeshHostInternal::AmpCircuitClient(*m) &&
                               MeshHostInternal::AmpCircuitClient(*m)->IsStarted() &&
                               MeshHostInternal::AmpCircuitHops(*m);
  auto circuit = use_amp_circuit ? MeshHostInternal::CircuitDeps(*m) : std::nullopt;
  if (!circuit) {
    circuit_hop_reach_.reset();
    return;
  }
  auto reach = std::make_unique<AmpCircuitHopReach>(
      circuit->tunnel, circuit->hops, circuit->links,
      // Reach's dial surface and punch step are this object's reachability pieces (owned here, stable).
      [rendezvous = &rendezvous_](const std::string& exclude) { return rendezvous->DialableRelayIds(exclude); },
      [punch = &punch_](const std::string& target_peer_id, const PeerReachRole role,
                        PunchIntroducerWalk::Done on_done) {
        punch->TryColdPunchAsync(target_peer_id, std::move(on_done), role);
      },
      [punch = &punch_](const std::string& introducer_peer_key, const std::string& target_peer_id,
                        PunchIntroducerWalk::Done on_done) {
        punch->TryUpgradePunchAsync(introducer_peer_key, target_peer_id, std::move(on_done));
      },
      io.post_io, io.post_after);
  reach->SetPeerLoads(&m->PeerLoads());
  // Circuit reach reports from inside its own handling: note it (and run the consumer hook) after.
  reach->SetOnRelayChosen(
      [this, alive = deferred_.token(), snap = deferred_.Snapshot()](const std::string& relay_peer_key) {
        if (relay_peer_key.empty() || !pp::Lifetime::Alive(alive, snap)) {
          return;
        }
        Post([this, alive, snap, relay_peer_key]() {
          if (!pp::Lifetime::Alive(alive, snap)) {
            return;
          }
          rendezvous_.NoteChosenRelay(relay_peer_key);
          log().info << "circuit rendezvous chosen R1=" << LogKey(relay_peer_key);
          if (on_relay_chosen_) {
            on_relay_chosen_(relay_peer_key);
          }
        });
      });
  reach->SetStopping([m]() { return m->IsStopping(); }); // reset before the mesh goes
  circuit_hop_reach_ = std::move(reach);
  log().info << "circuit-hop reach=amp";
}

void MeshConnectivity::BindTestPath(IDialRegistry* dial, ICircuitHopReach* circuit_reach,
                                    std::shared_ptr<pp::SerialExecutor> lane) {
  RunEdge([&]() {
    test_dial_ = dial;
    test_circuit_reach_ = circuit_reach;
    test_lane_ = std::move(lane);
  });
}

std::shared_ptr<MeshPort> MeshConnectivity::Port(const std::string& protocol_id, pp::amp::ChannelPolicy policy) {
  return Port(protocol_id, pp::amp::PortPolicies{std::move(policy)});
}

std::shared_ptr<MeshPort> MeshConnectivity::Port(const std::string& protocol_id, pp::amp::PortPolicies policies) {
  std::shared_ptr<MeshPort> port;
  if (policies.empty()) {
    return port;
  }
  RunEdge([&]() {
    MeshHost* m = wired_ ? mesh() : nullptr;
    pp::amp::AmpStack* amp = m ? MeshHostInternal::Amp(*m) : nullptr;
    auto lane = StateLane();
    if (!amp || !lane || !Dial()) {
      return; // not wired: no port
    }
    // Amp's port with one policy is the one-policy port it always was (Port(id, ChannelPolicy)).
    auto amp_port = policies.size() == 1 ? amp->Runtime().Port(protocol_id, policies.front())
                                         : amp->Runtime().Port(protocol_id, policies);
    port =
        std::shared_ptr<MeshPort>(new MeshPort(*this, *m, std::move(amp_port), lane, protocol_id, std::move(policies)));
    std::erase_if(ports_, [](const std::weak_ptr<MeshPort>& p) { return p.expired(); });
    ports_.push_back(port);
  });
  return port;
}

std::vector<std::shared_ptr<MeshPort>> MeshConnectivity::DetachPorts() {
  // In an edge: on the lane, or on the caller once the lane dropped it (a stopped mesh).
  std::vector<std::shared_ptr<MeshPort>> detached;
  for (const auto& weak : std::exchange(ports_, {})) {
    if (auto port = weak.lock()) {
      port->Detach();
      detached.push_back(std::move(port));
    }
  }
  return detached;
}

IDialRegistry* MeshConnectivity::Dial() const {
  return test_dial_ ? test_dial_ : dial_registry_.get();
}

ICircuitHopReach* MeshConnectivity::CircuitReach() const {
  return test_circuit_reach_ ? test_circuit_reach_ : circuit_hop_reach_.get();
}

void MeshConnectivity::InvalidateAsyncOps() {
  std::vector<std::shared_ptr<MeshPort>> detached;
  RunEdge([&]() { detached = InvalidateOnEdge(); });
  DrainReads(detached);
}

std::vector<std::shared_ptr<MeshPort>> MeshConnectivity::InvalidateOnEdge() {
  auto detached = DetachPorts(); // first: their reach parks on the rendezvous and dials through the objects below
  rendezvous_.Invalidate();
  wired_ = false;
  PublishLocalView({}); // consumers stop seeing the mesh about to be torn down
  if (const auto lane = StateLane(); lane && local_view_timer_ != 0) {
    lane->CancelTimer(local_view_timer_);
  }
  local_view_timer_ = 0;
  if (auto* amp = dynamic_cast<AmpCircuitHopReach*>(circuit_hop_reach_.get())) {
    amp->SetOnRelayChosen({});
  }
  deferred_.Invalidate();
  objects_.Invalidate(); // mesh stop: in-flight attaches/probes must not reach the objects after reset
  AnswerPending();       // their answers were bound to what was just invalidated
  return detached;
}

void MeshConnectivity::DrainReads(const std::vector<std::shared_ptr<MeshPort>>& ports) {
  // Off the lane, the edge done: a read that took its guest before the detach ends before the mesh's stop can free the
  // runtime it reads. One that starts now sees the port detached.
  for (const auto& port : ports) {
    port->DrainReads();
  }
}

void MeshConnectivity::ResetDialRegistry() {
  RunEdge([&]() {
    DetachPorts();
    objects_.Invalidate();
    if (dial_registry_) {
      // The transport runs on: the open bookings end while the links are set (not at a stop, where they may be gone).
      dial_registry_->EndBookings();
    }
    dial_registry_.reset();
  });
}

void MeshConnectivity::ResetAfterMeshStop() {
  std::lock_guard edge(edge_mu_);
  RunEdge([&]() {  // the runtime has stopped (or gone): on the caller, under its io lock while it lasts
    DetachPorts(); // InvalidateAsyncOps did, before the mesh stopped (Amp's ports need their runtime)
    objects_.Invalidate();
    deferred_.Invalidate();
    dial_registry_.reset();
    circuit_hop_reach_.reset();
    work_.reset();
  });
  SetStateLane(nullptr);
  AnswerPending(); // posted to the stopped mesh's lane: they would never run now
}

void MeshConnectivity::Clear() {
  std::lock_guard edge(edge_mu_);
  std::vector<std::shared_ptr<MeshPort>> detached;
  RunEdge([&]() {
    detached = InvalidateOnEdge(); // drained below, off the lane
    dial_registry_.reset();
    circuit_hop_reach_.reset();
    test_dial_ = nullptr;
    test_circuit_reach_ = nullptr;
    test_lane_.reset();
    rendezvous_.Clear();
    peer_listen_mas_.clear();
    listen_book_registered_.clear();
    peer_relays_.clear();
    PublishListenBook();
  });
  DrainReads(detached);
  SetStateLane(nullptr);
  AnswerPending(); // posted to the lane just left: they would never run now
  SetHopPolicy({});
}

// --- peer listen book -----------------------------------------------------------------------------

void MeshConnectivity::RegisterPeerListenMultiaddrs(const std::string& key, const std::vector<std::string>& multiaddrs,
                                                    std::function<void(const std::string& peer_id)> on_registered) {
  RegisterListenMultiaddrs(key, multiaddrs, pp::amp::AddressProof::Proved, std::move(on_registered)); // its user's word
}

void MeshConnectivity::RegisterFoundListenMultiaddrs(const std::string& peer_id,
                                                     const std::vector<std::string>& multiaddrs,
                                                     std::function<void(const std::string& peer_id)> on_registered,
                                                     std::shared_ptr<const bool> cut) {
  RegisterListenMultiaddrs(peer_id, multiaddrs, pp::amp::AddressProof::Unproven, std::move(on_registered),
                           std::move(cut));
}

void MeshConnectivity::RegisterListenMultiaddrs(const std::string& key, const std::vector<std::string>& multiaddrs,
                                                const pp::amp::AddressProof proof,
                                                std::function<void(const std::string& peer_id)> on_registered,
                                                std::shared_ptr<const bool> cut) {
  auto pending = registrations_.Hold(std::move(on_registered), AnswerNotRegistered);
  if (!pending) {
    return; // the registry never closes; answered at once if it did
  }
  Post([this, key, multiaddrs, proof, pending, cut]() {
    bool book_changed = false;
    const std::string peer_id = RegisterPeerListenMultiaddrsOnLane(key, multiaddrs, proof, cut && *cut, &book_changed);
    if (book_changed) {
      PublishListenBook(); // before the answer: its caller reads the book with what it said
    }
    (void)pending->Answer(peer_id);
  });
}

std::shared_ptr<const MeshConnectivity::ListenBook> MeshConnectivity::PeerListenBook() const {
  std::lock_guard lock(listen_book_mu_);
  return listen_book_;
}

void MeshConnectivity::PublishListenBook() {
  auto book = std::make_shared<const ListenBook>(peer_listen_mas_);
  std::lock_guard lock(listen_book_mu_);
  listen_book_ = std::move(book);
}

bool MeshConnectivity::NoteSaidOnLane(const std::string& key, const std::vector<std::string>& said) {
  assert(OnStateLane());
  if (said.empty()) {
    return false;
  }
  listen_book_registered_[key] = ++listen_book_registrations_;
  auto entry = peer_listen_mas_.find(key);
  if (entry == peer_listen_mas_.end()) {
    if (peer_listen_mas_.size() >= kMaxListenBookKeys) {
      // A bound: the key registered longest ago leaves the book (its dial endpoints stay as they are).
      auto oldest = listen_book_registered_.end();
      for (auto it = listen_book_registered_.begin(); it != listen_book_registered_.end(); ++it) {
        if (it->first != key && (oldest == listen_book_registered_.end() || it->second < oldest->second)) {
          oldest = it;
        }
      }
      if (oldest != listen_book_registered_.end()) {
        peer_listen_mas_.erase(oldest->first);
        listen_book_registered_.erase(oldest);
      }
    }
    entry = peer_listen_mas_.emplace(key, std::vector<std::string>{}).first;
  }
  std::vector<std::string> next;
  next.reserve(entry->second.size() + said.size());
  for (const std::string& ma : entry->second) {
    if (std::find(said.begin(), said.end(), ma) == said.end()) {
      next.push_back(ma);
    }
  }
  next.insert(next.end(), said.rbegin(), said.rend()); // the newest end, worst first: a registration's best go last
  if (next.size() > kMaxListenAddressesPerKey) {
    next.erase(next.begin(), next.end() - static_cast<std::ptrdiff_t>(kMaxListenAddressesPerKey));
  }
  if (next == entry->second) {
    return false;
  }
  entry->second = std::move(next);
  return true;
}

std::string MeshConnectivity::RegisterPeerListenMultiaddrsOnLane(const std::string& key,
                                                                 const std::vector<std::string>& multiaddrs,
                                                                 const pp::amp::AddressProof proof, const bool cut,
                                                                 bool* book_changed) {
  assert(OnStateLane());
  if (key.empty() || multiaddrs.empty()) {
    return {};
  }
  AmpDialLocalContext local = CollectAmpDialLocalContext();
  {
    std::lock_guard lock(test_hold_mu_);
    if (test_lan_ipv4_hosts_) {
      local.lan_ipv4_hosts = *test_lan_ipv4_hosts_;
    }
  }
  // A DHT record that names no address on this host's LAN says nothing of one: a publisher leaves its LAN addresses
  // out beside a public one (docs/DHT.md § 4.5). The address the peer is dialled at stays, when it is on this host's
  // LAN now (docs/PEER_REACH.md § 4.4).
  std::optional<std::string> kept;
  if (proof == pp::amp::AddressProof::Unproven && dial_registry_ &&
      std::none_of(multiaddrs.begin(), multiaddrs.end(),
                   [&local](const std::string& ma) { return OnOurLan(ma, local); })) {
    if (auto preferred = dial_registry_->HeldMultiaddr(key); preferred && OnOurLan(*preferred, local)) {
      kept = std::move(*preferred);
    }
  }
  std::vector<std::string> listed = multiaddrs;
  if (kept) {
    listed.push_back(*kept);
  }
  const std::vector<std::string> ranked = RankAmpDialMultiaddrs(std::move(listed), local);
  std::vector<std::string> said; // the peer's listen book: what it said, not what this host kept
  std::vector<std::string> dialable;
  size_t skipped_undialable = 0; // one log line for them all
  for (const std::string& ma : ranked) {
    if (ma.empty()) {
      continue;
    }
    if (ma != kept && said.size() < kMaxListenAddressesPerKey &&
        std::find(said.begin(), said.end(), ma) == said.end()) {
      said.push_back(ma);
    }
    if (dialable.size() >= kMaxDialAddressesPerKey) {
      continue;
    }
    if (IsUndialableLanListenAddress(ma)) {
      ++skipped_undialable;
      continue;
    }
    dialable.push_back(ma);
  }
  if (skipped_undialable > 0) {
    log().info << "Peer listen addrs skipped undialable dial_key=" << LogKey(key) << " count=" << skipped_undialable;
  }
  const bool changed = NoteSaidOnLane(key, said);
  if (book_changed) {
    *book_changed = changed;
  }
  if (dialable.empty()) {
    return {};
  }
  const std::string peer_id = PeerIdFromListenMultiaddr(dialable.front());
  if (dial_registry_) {
    // Best-first through RegisterEndpoints (atomic DialBook replace). Single RegisterEndpoint
    // writes post async and out-of-order posts scramble Preferred / candidate order.
    (void)(proof == pp::amp::AddressProof::Unproven ? dial_registry_->RegisterUnprovenEndpoints(key, dialable)
                                                    : dial_registry_->RegisterEndpoints(key, dialable));
    dial_registry_->ClearDialBackoff(key);
    if (!peer_id.empty()) {
      dial_registry_->ClearDialBackoff(peer_id);
      if (deps_.note_lan_peer_id) {
        deps_.note_lan_peer_id(peer_id);
      }
    }
    if (cut) {
      // After the registration, as it was posted. By what the record names: a dial to an address this host kept is cut,
      // and the fresh dial tries it again first, briefly, then walks on.
      dial_registry_->CutDialNotNamed(key, multiaddrs);
    }
  } else if (deps_.register_direct_endpoint) {
    // No dial registry: worst → best single writes so the best ends Preferred.
    for (auto it = dialable.rbegin(); it != dialable.rend(); ++it) {
      deps_.register_direct_endpoint(key, *it);
      if (!peer_id.empty() && peer_id != key) {
        deps_.register_direct_endpoint(peer_id, *it);
      }
    }
  }
  for (const std::string& ma : dialable) {
    log().info << "Peer listen addr registered dial_key=" << LogKey(key) << " ma=" << logging::LogAddress(ma);
  }
  return peer_id;
}

void MeshConnectivity::RegisterPeerRelays(const std::string& peer_id, const std::vector<std::string>& relays) {
  Post([this, peer_id, relays]() { RegisterPeerRelaysOnLane(peer_id, relays); });
}

void MeshConnectivity::RegisterPeerRelaysOnLane(const std::string& peer_id, const std::vector<std::string>& relays) {
  assert(OnStateLane());
  if (peer_id.empty()) {
    return;
  }
  std::vector<std::string> kept = NamedRelays(relays, peer_id);
  if (kept.empty()) {
    peer_relays_.erase(peer_id);
    return;
  }
  if (peer_relays_.size() >= kMaxPeerRelaysBook && !peer_relays_.contains(peer_id)) {
    peer_relays_.erase(peer_relays_.begin()); // a bound, not a policy: a full book forgets one to learn one
  }
  peer_relays_[peer_id] = std::move(kept);
}

std::vector<std::string> MeshConnectivity::PeerRelaysOnLane(const std::string& peer_id) const {
  assert(OnStateLane());
  const auto it = peer_relays_.find(peer_id);
  return it == peer_relays_.end() ? std::vector<std::string>{} : it->second;
}

void MeshConnectivity::LookUpPeer(const std::string& peer_id, std::function<void(bool known)> done) {
  LookUpPeerFound(peer_id, [done = std::move(done)](const PeerLookUp& found) {
    if (done) {
      done(found.known);
    }
  });
}

void MeshConnectivity::LookUpPeerFound(const std::string& peer_id, std::function<void(PeerLookUp)> done) {
  LookUpPeerIn(peer_id, false, std::nullopt, std::move(done));
}

void MeshConnectivity::LookUpPeerAfterMiss(const std::string& peer_id, std::function<void(PeerLookUp)> done) {
  LookUpAfterMissHeld(peer_id, std::nullopt, std::move(done));
}

void MeshConnectivity::LookUpPeerAfterMiss(const std::string& peer_id, ReachTried tried,
                                           std::function<void(PeerLookUp)> done) {
  LookUpAfterMissHeld(peer_id, std::move(tried), std::move(done));
}

void MeshConnectivity::LookUpAfterMissHeld(const std::string& peer_id, std::optional<ReachTried> tried,
                                           std::function<void(PeerLookUp)> done) {
  std::function<void(std::function<void()>)> hold;
  {
    std::lock_guard lock(test_hold_mu_);
    hold = test_after_miss_hold_;
  }
  if (hold) {
    hold([this, peer_id, tried = std::move(tried), done = std::move(done)]() mutable {
      LookUpPeerIn(peer_id, true, std::move(tried), std::move(done));
    });
    return;
  }
  LookUpPeerIn(peer_id, true, std::move(tried), std::move(done));
}

bool MeshConnectivity::NoWayHereOnLane(const AmpDhtProtocol& dht, const PeerRoutingRecord& held,
                                       const std::optional<ReachTried>& tried) const {
  if (!tried || tried->since_ms <= 0) {
    return dht.NoWayHere(held); // no reach started: it tried nothing
  }
  DhtTriedHere here;
  here.relays = tried->relays;
  const PeerReachFacts facts = ReachFacts(held.peer_id);
  // What the last failed dial tried, if it failed since this reach started: an older one may be another reach's.
  if (facts.dial_failed_at_ms > 0 && facts.dial_failed_at_ms >= tried->since_ms) {
    here.addresses = facts.dial_failed_at;
  }
  // Every address this host's dials went to and failed at since the reach started, proved or not: its own dials' fact.
  for (const PeerReachFacts::Tried& t : facts.dial_tried) {
    if (t.at_ms >= tried->since_ms) {
      here.addresses.push_back(t.address);
    }
  }
  return dht.NoWayHere(held, here);
}

void MeshConnectivity::HoldLookUpsAfterMissForTest(std::function<void(std::function<void()> go)> hold) {
  std::lock_guard lock(test_hold_mu_);
  test_after_miss_hold_ = std::move(hold);
}

void MeshConnectivity::SetLanIpv4HostsForTest(std::optional<std::vector<std::string>> hosts) {
  std::lock_guard lock(test_hold_mu_);
  test_lan_ipv4_hosts_ = std::move(hosts);
}

void MeshConnectivity::RunOnceDialClosed(const std::string& peer_id, std::function<void()> run,
                                         const int64_t waited_from_ms) {
  const std::shared_ptr<pp::SerialExecutor> lane = StateLane();
  const int64_t now_ms = PeerReachRecord::NowMs();
  if (!lane || !reach_record_->DialClosing(peer_id, now_ms)) {
    run();
    return;
  }
  if (now_ms - waited_from_ms >= kDialCloseWaitAtMost.count()) {
    // Read without the last attempt's address: a record held that names only it is dialled once more.
    log().info << "DHT lookup after a miss: the dial's last attempt was not told in " << kDialCloseWaitAtMost.count()
               << " ms; read without it peer=" << logging::LogId(peer_id);
    run();
    return;
  }
  (void)lane->PostAfter(kDialCloseRecheck, deferred_.Bind([this, peer_id, run = std::move(run), waited_from_ms]() {
    RunOnceDialClosed(peer_id, run, waited_from_ms);
  }));
}

void MeshConnectivity::LookUpPeerIn(const std::string& peer_id, const bool after_miss, std::optional<ReachTried> tried,
                                    std::function<void(PeerLookUp)> done) {
  // Held until answered (v11.4.1): an edge that invalidates the wiring answers what is still pending not known.
  auto pending = lookups_.Hold(std::move(done), AnswerNotKnown);
  if (!pending) {
    return; // the registry never closes; answered at once if it did
  }
  const auto tell = [pending](PeerLookUp found) { (void)pending->Answer(std::move(found)); };
  const auto known = [](const bool is_known, std::string helper = {}) {
    PeerLookUp found;
    found.known = is_known;
    found.helper = std::move(helper);
    return found;
  };
  auto run = [this, peer_id, after_miss, tried = std::move(tried), tell, known]() {
    IDialRegistry* dial = Dial();
    MeshHost* m = wired_ ? mesh() : nullptr;
    if (peer_id.empty() || !dial || !m) {
      tell(known(false));
      return;
    }
    // After a miss, what it was dialable at just failed: it is looked up all the same (docs/DHT.md § 4.4).
    if (dial->IsConnected(peer_id) || (!after_miss && dial->IsDialableByOwnAddress(peer_id))) {
      tell(known(true));
      return;
    }
    AmpDhtProtocol* dht = MeshHostInternal::AmpDht(*m);
    if (!dht || !dht->IsStarted()) {
      tell(known(false));
      return;
    }
    if (after_miss) {
      // The record held is what the reach failed at only if it is the one a lookup registered last, and the reach's
      // dials found its key in the dial book. Another (a STORE taken here, a walk of the DHT's own), or that one when
      // the book let its key go (ReachTried::none_booked) or holds none of the peer's own addresses now (the peer
      // booked alone), is registered now and dialled, with no walk, unless every way it names is one the reach record
      // holds down or this reach tried here: then it was dialled in effect, and the walk looks past it (docs/DHT.md
      // § 4.4).
      const bool none_booked = (tried && tried->none_booked) || !dial->IsDialableByOwnAddress(peer_id);
      if (std::optional<PeerRoutingRecord> held = dht->LocalRecord(peer_id);
          held && (none_booked || !DhtRegisteredOnLane(peer_id, {held->seq, held->issued_at})) &&
          !NoWayHereOnLane(*dht, *held, tried)) {
        const std::vector<std::string> relays = PeerRoutingRecordRelays(*held);
        if (!held->multiaddrs.empty() || !relays.empty()) {
          log().info << "DHT lookup after a miss: the record held was not dialled yet peer=" << logging::LogId(peer_id);
          auto cut = std::make_shared<const bool>(NewerThanRegisteredOnLane(peer_id, {held->seq, held->issued_at}));
          NoteDhtRegisteredOnLane(peer_id, {held->seq, held->issued_at});
          RegisterPeerRelaysOnLane(peer_id, relays);
          if (held->multiaddrs.empty()) {
            tell(known(true));
            return;
          }
          RegisterFoundListenMultiaddrs(
              peer_id, held->multiaddrs,
              [this, tell, known, named = !relays.empty()](const std::string& registered) {
                Post([tell, known, is_known = !registered.empty() || named]() { tell(known(is_known)); });
              },
              std::move(cut));
          return;
        }
      }
    }
    // On the lane: the lookup starts at once, and answers where it finishes (the lane, or here when it cannot start).
    auto looked = deferred_.Bind([this, peer_id, tell, known](const AmpDhtProtocol::FindPeerRoe& found) {
      if (!found && found.error().GetCode() == AmpDhtProtocol::Err::ConcurrencyLimit) {
        // Refused here (the lookups in flight at their cap): not looked at, no word on the peer (docs/DHT.md § 8.4).
        log().info << "DHT lookup not looked at peer=" << logging::LogId(peer_id) << " error=" << found.error().message;
        PeerLookUp refused;
        refused.not_looked = true;
        Post([tell, refused]() { tell(refused); });
        return;
      }
      if (found && found.value().nothing_newer) {
        // Nothing newer than what failed: nothing to register, and the address that failed is not dialled again.
        log().info << "DHT lookup after a miss found nothing newer peer=" << logging::LogId(peer_id);
        PeerLookUp nothing;
        nothing.nothing_newer = true;
        Post([this, peer_id, tell, known, nothing]() {
          // The walk may have reached the peer itself (a hint at a new address): connected now, it is known.
          IDialRegistry* dial = Dial();
          tell(dial && dial->IsConnected(peer_id) ? known(true) : nothing);
        });
        return;
      }
      // The relays it names (HR005): a home node nothing dials directly is known by them.
      const std::vector<std::string> relays =
          found ? PeerRoutingRecordRelays(found.value().record) : std::vector<std::string>{};
      if (!found || (found.value().record.multiaddrs.empty() && relays.empty())) {
        log().info << "DHT lookup found no address peer=" << logging::LogId(peer_id)
                   << (found ? std::string() : " error=" + found.error().message);
        PeerLookUp none = known(false);
        none.nobody_answered = !found && found.error().GetCode() == AmpDhtProtocol::Err::NobodyAnswered;
        Post([tell, none]() { tell(none); });
        return;
      }
      // The helper as a relay is keyed: by the PeerId of the link its dial key reaches (an alias or an address names
      // none), else by the key itself. A found record is answered where the lookup finished: the mesh's io lane, the
      // DHT's (only a lookup that did not start answers elsewhere, and it found nothing). SnapshotByDialKey is safe
      // there: Amp's link-state reads are any thread's, and on the lane they read the table directly (AmpRuntime.h).
      std::string helper = found.value().helper;
      if (MeshHost* host = helper.empty() ? nullptr : mesh()) {
        if (pp::amp::AmpStack* amp = MeshHostInternal::Amp(*host)) {
          if (std::string linked = amp->Runtime().SnapshotByDialKey(helper).peer_id; !linked.empty()) {
            helper = std::move(linked);
          }
        }
      }
      const RegisteredRecord registered{found.value().record.seq, found.value().record.issued_at};
      if (found.value().record.multiaddrs.empty()) { // a record with relays alone (docs/DHT.md § 8.5)
        Post([this, peer_id, relays, registered, tell, known, helper]() {
          RegisterPeerRelaysOnLane(peer_id, relays);
          NoteDhtRegisteredOnLane(peer_id, registered);
          tell(known(true, helper));
        });
        return;
      }
      // Read on the lane before this record is noted, and by the registration posted after it (one lane, in order).
      auto cut = std::make_shared<bool>(false);
      Post([this, peer_id, relays, registered, cut]() {
        RegisterPeerRelaysOnLane(peer_id, relays);
        *cut = NewerThanRegisteredOnLane(peer_id, registered);
        NoteDhtRegisteredOnLane(peer_id, registered);
      });
      RegisterFoundListenMultiaddrs(
          peer_id, found.value().record.multiaddrs,
          [this, tell, known, helper, named = !relays.empty()](const std::string& registered) {
            // The dial registry posts its write to the lane: told after it, so the peer reads dialable by then.
            Post([tell, known, helper, is_known = !registered.empty() || named]() {
              tell(known(is_known, is_known ? helper : std::string()));
            });
          },
          cut);
    });
    if (after_miss) {
      dht->FindPeerAfterMiss(peer_id, std::move(looked));
    } else {
      dht->FindPeer(peer_id, std::move(looked));
    }
  };
  if (!after_miss) {
    Post(std::move(run));
    return;
  }
  // After a miss: what the reach's dial tried is read once that dial is closed (PeerReachRecord::DialClosing).
  Post([this, peer_id, run = std::move(run)]() { RunOnceDialClosed(peer_id, run, PeerReachRecord::NowMs()); });
}

void MeshConnectivity::NoteDhtRegisteredOnLane(const std::string& peer_id, const RegisteredRecord record) {
  if (dht_registered_.size() >= kMaxPeerRelaysBook && !dht_registered_.contains(peer_id)) {
    dht_registered_.clear(); // its peers' next lookup after a miss registers the held record once more
  }
  // The last one registered, whatever its seq: one held later at a lower seq (the higher expired) is another record.
  // Two lookups' answers posted out of order cost at most one more dial: the held record, registered then.
  dht_registered_[peer_id] = record;
}

bool MeshConnectivity::DhtRegisteredOnLane(const std::string& peer_id, const RegisteredRecord record) const {
  const auto it = dht_registered_.find(peer_id);
  return it != dht_registered_.end() && it->second == record;
}

bool MeshConnectivity::NewerThanRegisteredOnLane(const std::string& peer_id, const RegisteredRecord record) const {
  const auto it = dht_registered_.find(peer_id);
  return it == dht_registered_.end() || record.seq > it->second.seq;
}

bool MeshConnectivity::PeerLanConfirmed(const std::string& peer_id) const {
  if (peer_id.empty()) {
    return false;
  }
  MeshHost* m = mesh();
  auto chat = m ? MeshHostInternal::ChatDeps(*m) : std::nullopt;
  return chat && chat->links.PublishedIsConnected(peer_id); // published: the calls owner asks
}

// --- reach ----------------------------------------------------------------------------------------

CircuitReachRoe MeshConnectivity::TryEnsureCircuitHopReachable(const std::string& hop_peer_id) {
  if (MeshHost* m = mesh(); m && m->IsStopping()) {
    return CircuitReachFailure::Of(CircuitReachErr::Unavailable, "shutdown in progress");
  }
  if (!circuit_hop_reach_) {
    return CircuitReachFailure::Of(CircuitReachErr::Unavailable, "Amp circuit reach required");
  }
  return circuit_hop_reach_->TryEnsureHopReachable(hop_peer_id);
}

CircuitReachRoe MeshConnectivity::TryEnsurePeerReachable(const std::string& peer_key) {
  if (MeshHost* m = mesh(); m && m->IsStopping()) {
    return CircuitReachFailure::Of(CircuitReachErr::Unavailable, "shutdown in progress");
  }
  if (!circuit_hop_reach_) {
    return CircuitReachFailure::Of(CircuitReachErr::Unavailable, "Amp circuit reach required");
  }
  if (peer_key.empty()) {
    return CircuitReachFailure::Of(CircuitReachErr::BadRequest, "missing peer");
  }
  return circuit_hop_reach_->TryEnsurePeerReachable(peer_key);
}

void MeshConnectivity::TryEnsurePeerReachableAsync(const std::string& peer_key, CircuitReachDone on_done) {
  if (!on_done) {
    return;
  }
  if (MeshHost* m = mesh(); m && m->IsStopping()) {
    on_done(CircuitReachFailure::Of(CircuitReachErr::Unavailable, "shutdown in progress"));
  } else if (!circuit_hop_reach_) {
    on_done(CircuitReachFailure::Of(CircuitReachErr::Unavailable, "Amp circuit reach required"));
  } else if (peer_key.empty()) {
    on_done(CircuitReachFailure::Of(CircuitReachErr::BadRequest, "missing peer"));
  } else if (auto pending = reaches_.Hold(std::move(on_done), AnswerReachStopped)) {
    circuit_hop_reach_->TryEnsurePeerReachableAsync(
        peer_key, [pending](CircuitReachRoe reached) { (void)pending->Answer(std::move(reached)); });
  }
}

void MeshConnectivity::AnswerPending() {
  lookups_.AnswerAll(AnswerNotKnown);
  punches_.AnswerAll(AnswerPunchStopped);
  registrations_.AnswerAll(AnswerNotRegistered);
  reaches_.AnswerAll(AnswerReachStopped);
}

} // namespace pp::mesh
