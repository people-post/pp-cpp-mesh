#include "mesh/connectivity/MeshPort.h"
#include "mesh/host/MeshHostInternal.h"

#include "amp/link/AmpRuntime.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/MeshHost.h"
#include "mesh/reach/PeerReachRecord.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <utility>

namespace pp::mesh {

namespace {

using pp::amp::PortOpenErr;
using pp::amp::PortOpenFailure;
using pp::amp::PortOpenRoe;

PortOpenFailure Fail(const PortOpenErr err, std::string message) {
  return PortOpenFailure::Of(err, std::move(message));
}

PortOpenFailure Rewired() {
  return Fail(PortOpenErr::LinkGone, "mesh port: the mesh was rewired (make a new port)");
}

PortOpenFailure Gone() {
  return Fail(PortOpenErr::LinkGone, "mesh port: the port is gone");
}

/** ExistingLinkOnly: the disclosure gate's mode, with no path of its own to build. */
bool ExistingLinkOnly(const PeerReachRequest& request) {
  return request.mode == PeerReachMode::ExistingLinkOnly;
}

/** ExistingLinkOnly: the link to the peer went before its channel opened. */
PortOpenFailure ExistingLinkWent() {
  return Fail(PortOpenErr::NoAddress, "mesh port: the link to the peer went (existing link only)");
}

} // namespace

PortOpenErr PortOpenErrOf(const PeerReachCoordinator::Err err) {
  using Err = PeerReachCoordinator::Err;
  switch (err) {
    case Err::Ok:
      return PortOpenErr::Ok;
    case Err::NoEndpoint:
    case Err::BadRequest: // no peer key: nothing to find an address for
      return PortOpenErr::NoAddress;
    case Err::DialInBackoff:
    case Err::DialBusy:
      return PortOpenErr::Busy;
    case Err::Refused: // the handshake failed
      return PortOpenErr::HandshakeFailed;
    case Err::VersionMismatch:
      return PortOpenErr::VersionMismatch;
    case Err::Cancelled:
      return PortOpenErr::LinkGone;
    case Err::Unavailable:
    case Err::NoAnswer:
    case Err::TransportFailed:
    case Err::CircuitFailed:
    case Err::NotConnected:
    case Err::Generic:
    case Err::OutsideAudience: // a direct upgrade's refusal; an open goes through a relay instead
      return PortOpenErr::Unreachable;
  }
  return PortOpenErr::Unreachable;
}

const char* PeerReachErrName(const PeerReachCoordinator::Err err) {
  using Err = PeerReachCoordinator::Err;
  switch (err) {
    case Err::Ok:
      return "Ok";
    case Err::Unavailable:
      return "Unavailable";
    case Err::BadRequest:
      return "BadRequest";
    case Err::Cancelled:
      return "Cancelled";
    case Err::NoEndpoint:
      return "NoEndpoint";
    case Err::DialInBackoff:
      return "DialInBackoff";
    case Err::DialBusy:
      return "DialBusy";
    case Err::NoAnswer:
      return "NoAnswer";
    case Err::Refused:
      return "Refused";
    case Err::TransportFailed:
      return "TransportFailed";
    case Err::CircuitFailed:
      return "CircuitFailed";
    case Err::NotConnected:
      return "NotConnected";
    case Err::VersionMismatch:
      return "VersionMismatch";
    case Err::Generic:
      return "Generic";
    case Err::OutsideAudience:
      return "OutsideAudience";
  }
  return "?";
}

/** One Open: answered once — by the open's end, the deadline, or a detach. Any thread may answer it. */
struct MeshPort::Attempt {
  Attempt(MeshPortOpenCb cb, std::shared_ptr<pp::SerialExecutor> on) : done(std::move(cb)), lane(std::move(on)) {}
  MeshPortOpenCb done;
  const std::shared_ptr<pp::SerialExecutor> lane;
  std::atomic<bool> answered{false};
  std::atomic<pp::SerialExecutor::TimerId> deadline_timer{0};
  /** Amp clock. Set before the attempt is posted. */
  int64_t deadline_ms = 0;

  // What to open, set before the attempt is posted: by link (no reach), or to a peer as `request` says.
  std::optional<pp::amp::LinkHandle> link;
  std::string peer_id;
  PeerReachRequest request;
  /** None: the port's first policy (Amp's Open without a class). */
  std::optional<pp::amp::ChannelClass> cls;
  pp::amp::PortHandlers handlers;

  /**
   * The lane's: the reach in flight (0: none), whether it reached the peer, whether the DHT looked the peer up for this
   * open (one lookup an open: one the DHT refused here is none), and whether the lookup before the reach was asked.
   */
  PeerReachId reach_id = 0;
  bool reached = false;
  bool looked_up = false;
  bool asked_early = false;
  /** The lane's: `request.advertised_relays` came from the relays the mesh knows for the peer (refreshed on a retry). */
  bool relays_from_book = false;
  /**
   * The lane's: the lookup after a miss started beside the reach, at a dial that failed at a proved address or at one
   * the record held names (docs/DHT.md § 4.4). The watch lives while the reach runs; then the lookup is Pending until
   * it answers: Found (it registered a record), NothingNewer (the record held is all there is: the open's failure says
   * so), Spent, or None again (handed back: refused here, or nobody answered). The reach's failure is kept while it is
   * Pending: the lookup's answer says what follows.
   */
  enum class Beside { None, Pending, Found, NothingNewer, Spent };
  std::shared_ptr<void> miss_watch;
  Beside beside = Beside::None;
  std::optional<PeerReachCoordinator::Failure> failed_meanwhile;
  /**
   * The lane's: when this open's first reach started (PeerReachRecord::NowMs; 0 before). A lookup after a miss reads
   * only a failed dial since then as one this open tried (MeshConnectivity::ReachTried).
   */
  int64_t reach_started_ms = 0;
  /**
   * The lane's: the last reach's dials found the peer's key out of the dial book
   * (PeerReachCoordinator::DialsSeen::none_booked), or the open found nothing to try (MeshConnectivity::ReachTried).
   */
  bool none_booked = false;

  /** False when it was answered already. */
  bool Answer(MeshPortOpenRoe result) {
    if (answered.exchange(true, std::memory_order_acq_rel)) {
      return false;
    }
    if (const auto timer = deadline_timer.exchange(0); timer != 0 && lane) {
      lane->CancelTimer(timer);
    }
    auto cb = std::move(done);
    done = nullptr;
    if (cb) {
      cb(std::move(result));
    }
    return true;
  }
};

MeshPort::MeshPort(MeshConnectivity& connectivity, MeshHost& mesh, std::shared_ptr<pp::amp::ProtocolPort> amp,
                   std::shared_ptr<pp::SerialExecutor> lane, std::string protocol_id, pp::amp::PortPolicies policies)
    : protocol_id_(std::move(protocol_id)),
      policies_(std::move(policies)),
      lane_(std::move(lane)),
      connectivity_(&connectivity),
      mesh_(&mesh),
      amp_(std::move(amp)) {
  assert(!policies_.empty());
}

MeshPort::~MeshPort() {
  // Not detached: the reach's state lives on the lane, so it goes there (inline when this runs there, or the lane is
  // stopped: RunAndWait runs it on the caller then).
  if (reach_) {
    if (lane_) {
      lane_->RunAndWait([this]() { reach_.reset(); });
    } else {
      reach_.reset();
    }
  }
}

bool MeshPort::Serve(pp::amp::ProtocolPort::Inbound on_inbound) {
  std::shared_ptr<pp::amp::ProtocolPort> amp;
  {
    std::lock_guard lock(mu_);
    amp = amp_;
  }
  return amp && amp->Serve(std::move(on_inbound));
}

void MeshPort::StopServing() {
  std::shared_ptr<pp::amp::ProtocolPort> amp;
  {
    std::lock_guard lock(mu_);
    amp = amp_;
  }
  if (amp) {
    amp->StopServing();
  }
}

bool MeshPort::IsServing() const {
  std::lock_guard lock(mu_);
  return amp_ && amp_->IsServing();
}

bool MeshPort::Detached() const {
  std::lock_guard lock(mu_);
  return detached_;
}

int64_t MeshPort::NowMs() const {
  // Under the lock: the mesh is alive until a detach clears it (a clock read, calling nothing back).
  std::lock_guard lock(mu_);
  return mesh_ && MeshHostInternal::Amp(*mesh_) ? MeshHostInternal::Amp(*mesh_)->Runtime().NowMs() : 0;
}

void MeshPort::Forget(const AttemptPtr& attempt) {
  std::lock_guard lock(mu_);
  pending_.erase(attempt);
}

void MeshPort::Open(const std::string& peer_id, const std::chrono::milliseconds within, pp::amp::PortHandlers handlers,
                    MeshPortOpenCb done) {
  auto attempt = std::make_shared<Attempt>(std::move(done), lane_);
  attempt->peer_id = peer_id;
  attempt->request.keys = {peer_id};
  attempt->handlers = std::move(handlers);
  Begin(attempt, within);
}

void MeshPort::Open(const pp::amp::LinkHandle link, const pp::amp::ChannelClass cls,
                    const std::chrono::milliseconds within, pp::amp::PortHandlers handlers, MeshPortOpenCb done) {
  auto attempt = std::make_shared<Attempt>(std::move(done), lane_);
  attempt->link = link;
  attempt->cls = cls;
  attempt->handlers = std::move(handlers);
  attempt->reached = true; // the link is the reach
  Begin(attempt, within);
}

void MeshPort::Open(const std::string& peer_id, const PeerReachRequest& request, const pp::amp::ChannelClass cls,
                    const std::chrono::milliseconds within, pp::amp::PortHandlers handlers, MeshPortOpenCb done) {
  auto attempt = std::make_shared<Attempt>(std::move(done), lane_);
  attempt->peer_id = peer_id;
  attempt->request = request;
  // `peer_id` is the primary key; the request's keys stay as aliases.
  std::vector<std::string> keys{peer_id};
  for (const std::string& key : request.keys) {
    if (!key.empty() && key != peer_id) {
      keys.push_back(key);
    }
  }
  attempt->request.keys = std::move(keys);
  attempt->cls = cls;
  attempt->handlers = std::move(handlers);
  Begin(attempt, within);
}

void MeshPort::Begin(const AttemptPtr& attempt, const std::chrono::milliseconds within) {
  bool wired = false;
  {
    std::lock_guard lock(mu_);
    if (!detached_ && lane_ && mesh_ && MeshHostInternal::Amp(*mesh_)) {
      attempt->deadline_ms = MeshHostInternal::Amp(*mesh_)->Runtime().NowMs() + std::max<int64_t>(within.count(), 0);
      pending_.insert(attempt);
      wired = true;
    }
  }
  if (!wired) {
    (void)attempt->Answer(Rewired());
    return;
  }
  // The deadline: whatever is under way (the lookup, the reach, or Amp's open) is undone when it passes.
  const auto timer =
      lane_->PostAfter(std::max(within, std::chrono::milliseconds(0)), [weak = weak_from_this(), attempt]() {
        attempt->deadline_timer.store(0);
        const bool reached = attempt->reached;
        if (!attempt->Answer(Fail(PortOpenErr::Timeout, reached ? "mesh port: the channel did not open in time"
                                                                : "mesh port: the peer was not reached in time"))) {
          return;
        }
        if (auto self = weak.lock()) {
          self->Forget(attempt);
          if (self->reach_ && attempt->reach_id != 0) {
            self->reach_->Cancel(attempt->reach_id); // answered already: its callback sees that and does nothing
          }
        }
      });
  if (timer == 0) {
    Forget(attempt);
    (void)attempt->Answer(Fail(PortOpenErr::LinkGone, "mesh port: the mesh is stopped"));
    return;
  }
  attempt->deadline_timer.store(timer);
  lane_->Post([weak = weak_from_this(), attempt]() mutable {
    auto self = weak.lock();
    if (!self) {
      (void)attempt->Answer(Gone());
      return;
    }
    self->OpenOnLane(attempt);
  });
}

uint64_t MeshPort::ReachesStartedForTest() const {
  return reaches_started_.load(std::memory_order_relaxed);
}

void MeshPort::SetReachDialBudgetMsForTest(const int budget_ms) {
  const auto set = [this, budget_ms]() {
    if (PeerReachCoordinator* reach = Reach()) {
      reach->SetDialBudgetMsForTest(budget_ms);
    }
  };
  if (lane_) {
    lane_->RunAndWait(set);
  } else {
    set();
  }
}

PeerReachCoordinator* MeshPort::Reach() {
  assert(!lane_ || lane_->RunsTasksOnCurrentThread());
  if (reach_) {
    return reach_.get();
  }
  MeshConnectivity* connectivity = nullptr;
  MeshHost* mesh = nullptr;
  {
    std::lock_guard lock(mu_);
    if (detached_) {
      return nullptr;
    }
    connectivity = connectivity_;
    mesh = mesh_;
  }
  pp::amp::AmpStack* amp = MeshHostInternal::Amp(*mesh);
  if (!amp) {
    return nullptr;
  }
  // Built from the connectivity's own objects, as a product builds its reach (LabNode, an app's call media): they
  // stay until the detach that destroys this reach first (MeshConnectivity's edges).
  reach_ = std::make_unique<PeerReachCoordinator>(
      PeerReachPorts{connectivity->Dial(), connectivity->CircuitReach(), lane_,
                     [mesh]() { return mesh->AdvertisedListenMultiaddrs(); },
                     [runtime = &amp->Runtime()]() { return runtime->NowMs(); }});
  // The bootstrap-seed park (H010): without it the reach never dials a same-LAN peer's private address (the lab).
  reach_->SetSeedParkAwait(
      [rendezvous = &connectivity->Rendezvous()](std::function<void(bool)> parked, const int timeout_ms) {
        rendezvous->EnsureBootstrapSeedParkedAsync(std::move(parked), timeout_ms);
      });
  return reach_.get();
}

bool MeshPort::NothingToTry(const std::string& peer_id) const {
  MeshConnectivity* connectivity = nullptr;
  {
    std::lock_guard lock(mu_);
    connectivity = connectivity_;
  }
  IDialRegistry* dial = connectivity ? connectivity->Dial() : nullptr;
  if (!dial || dial->IsDialable(peer_id) || dial->IsConnected(peer_id)) {
    return false;
  }
  // A relay may hold the peer's reservation (a circuit by PeerId), an introducer may know its address (a punch).
  if (connectivity->CircuitReach() && !connectivity->Rendezvous().DialableRelayIds(peer_id).empty()) {
    return false;
  }
  const MeshPunchIntroducers introducers = connectivity->HopPolicy()->Introducers();
  return introducers.contact_peer_ids.empty() && introducers.seed_peer_ids.empty();
}

std::optional<pp::amp::AmpGuest> MeshPort::Guest() const {
  std::lock_guard lock(mu_);
  return mesh_ ? mesh_->AmpGuest() : std::nullopt;
}

template <typename T, typename Read>
T MeshPort::ReadThroughGuest(T none, const Read& read) const {
  std::optional<pp::amp::AmpGuest> guest;
  {
    std::lock_guard lock(mu_);
    guest = mesh_ ? mesh_->AmpGuest() : std::nullopt;
    if (!guest) {
      return none; // detached (or Amp down): nothing to read, nothing to wait for
    }
    ++reads_in_flight_; // the stop waits for this read (DrainReads) before the runtime can go
  }
  struct Ended {
    const MeshPort& port;
    ~Ended() {
      std::lock_guard lock(port.mu_);
      if (--port.reads_in_flight_ == 0) {
        port.reads_done_.notify_all();
      }
    }
  } ended{*this};
  return read(*guest);
}

void MeshPort::DrainReads() {
  std::unique_lock lock(mu_);
  reads_done_.wait(lock, [this] { return reads_in_flight_ == 0; }); // detached: none starts now
}

bool MeshPort::IsConnected(const std::string& key) const {
  return !key.empty() &&
         ReadThroughGuest(false, [&key](const pp::amp::AmpGuest& guest) { return guest.IsConnected(key); });
}

bool MeshPort::IsReachable(const std::string& peer_id) const {
  return !peer_id.empty() &&
         ReadThroughGuest(false, [&peer_id](const pp::amp::AmpGuest& guest) { return guest.IsReachable(peer_id); });
}

bool MeshPort::HasEndpoint(const std::string& key) const {
  return LinkSnapshot(key).has_endpoint;
}

std::optional<std::string> MeshPort::PreferredMultiaddr(const std::string& key) const {
  if (key.empty()) {
    return std::nullopt;
  }
  return ReadThroughGuest(std::optional<std::string>{},
                          [&key](const pp::amp::AmpGuest& guest) { return guest.PreferredMultiaddr(key); });
}

std::optional<std::string> MeshPort::HeldMultiaddr(const std::string& key) const {
  if (key.empty()) {
    return std::nullopt;
  }
  return ReadThroughGuest(std::optional<std::string>{},
                          [&key](const pp::amp::AmpGuest& guest) { return guest.HeldMultiaddr(key); });
}

pp::amp::PeerLinkSnapshot MeshPort::LinkSnapshot(const std::string& key) const {
  if (key.empty()) {
    return {};
  }
  return ReadThroughGuest(pp::amp::PeerLinkSnapshot{},
                          [&key](const pp::amp::AmpGuest& guest) { return guest.GetLinkSnapshot(key); });
}

bool MeshPort::LookUpAfterMiss(const AttemptPtr& attempt, const PeerReachCoordinator::Failure& failure) {
  using Err = PeerReachCoordinator::Err;
  const Err code = failure.GetCode();
  const bool missed = code == Err::NoEndpoint || code == Err::NoAnswer || code == Err::CircuitFailed ||
                      code == Err::NotConnected || code == Err::TransportFailed;
  if (!missed || attempt->request.mode != PeerReachMode::Reach) {
    return false;
  }
  if (attempt->beside == Attempt::Beside::Pending) {
    attempt->failed_meanwhile = failure; // the lookup beside the reach answers for it
    return true;
  }
  if (attempt->beside == Attempt::Beside::Found) {
    attempt->beside = Attempt::Beside::Spent;
    attempt->reach_id = 0;
    OpenOnLane(attempt); // it registered a record: one more reach, as after any lookup after a miss
    return true;
  }
  if (attempt->looked_up || HeldByAudience(attempt->peer_id, attempt->request.role)) {
    return false; // a peer outside the audience is never looked up
  }
  MeshConnectivity* connectivity = nullptr;
  {
    std::lock_guard lock(mu_);
    connectivity = connectivity_;
  }
  if (!connectivity || connectivity->HopPolicy()->DhtLookupInForce() == MeshDhtLookup::Off) {
    return false;
  }
  attempt->looked_up = true;
  attempt->reach_id = 0;
  // What the peer was dialable at just failed: the lookup looks past it (docs/DHT.md § 4.4).
  // What the reach tried: a record held that names no other way was dialled in effect, and the walk looks past it.
  // A reach whose dials found the key out of the dial book: the record registered last is a way again.
  MeshConnectivity::ReachTried tried{attempt->reach_started_ms, attempt->request.advertised_relays,
                                     attempt->none_booked};
  connectivity->LookUpPeerAfterMiss(
      attempt->peer_id, std::move(tried),
      [weak = weak_from_this(), attempt, failure](const MeshConnectivity::PeerLookUp& found) {
        auto self = weak.lock();
        if (!self) {
          (void)attempt->Answer(Gone());
          return;
        }
        if (found.known) {
          self->RankHelperAsCarrier(attempt, found.helper);
          self->OpenOnLane(attempt);
          return;
        }
        // Not found, nothing newer than what failed, or not looked at (the DHT refused it here): the reach's own
        // failure. Nothing is kept against the peer either way, so the next open asks again.
        self->Forget(attempt);
        (void)attempt->Answer(Fail(PortOpenErrOf(failure.GetCode()),
                                   failure.message + " [" + PeerReachErrName(failure.GetCode()) + "]" +
                                       (found.not_looked      ? " (the DHT did not look: its lookups at their cap)"
                                        : found.nothing_newer ? " (the DHT holds nothing newer)"
                                                              : "")));
      });
  return true;
}

void MeshPort::RankHelperAsCarrier(const AttemptPtr& attempt, const std::string& helper) const {
  MeshConnectivity* connectivity = nullptr;
  {
    std::lock_guard lock(mu_);
    connectivity = connectivity_;
  }
  if (!helper.empty() && connectivity && connectivity->HopPolicy()->helper_as_carrier == MeshHelperAsCarrier::Lower) {
    attempt->request.relay_last_in_band = helper;
  }
}

bool MeshPort::ShouldLookUp(const std::string& peer_id, const PeerReachRole role) const {
  MeshConnectivity* connectivity = nullptr;
  {
    std::lock_guard lock(mu_);
    connectivity = connectivity_;
  }
  if (!connectivity || connectivity->HopPolicy()->DhtLookupInForce() != MeshDhtLookup::Early) {
    return false;
  }
  IDialRegistry* dial = connectivity->Dial();
  return dial && !HeldByAudience(peer_id, role) && !dial->IsDialableByOwnAddress(peer_id) &&
         !dial->IsConnected(peer_id);
}

bool MeshPort::BookedAlone(const std::string& peer_id) const {
  MeshConnectivity* connectivity = nullptr;
  {
    std::lock_guard lock(mu_);
    connectivity = connectivity_;
  }
  IDialRegistry* dial = connectivity ? connectivity->Dial() : nullptr;
  return dial && dial->IsDialable(peer_id); // asked only for a peer with no address of its own (ShouldLookUp)
}

bool MeshPort::HeldByAudience(const std::string& peer_id, const PeerReachRole role) const {
  if (role != PeerReachRole::Peer) {
    return false;
  }
  MeshConnectivity* connectivity = nullptr;
  {
    std::lock_guard lock(mu_);
    connectivity = connectivity_;
  }
  IDialRegistry* dial = connectivity ? connectivity->Dial() : nullptr;
  return dial && !dial->AllowsDirect(peer_id);
}

void MeshPort::OpenOnLane(const AttemptPtr& attempt) {
  if (attempt->answered.load(std::memory_order_acquire)) {
    return;
  }
  if (attempt->link) {
    OpenThroughAmp(attempt); // on a link that is up: nothing to reach
    return;
  }
  PeerReachCoordinator* reach = Reach();
  if (!reach) {
    Forget(attempt);
    (void)attempt->Answer(Rewired());
    return;
  }
  const std::string& peer_id = attempt->peer_id;
  // The relays the peer names (a row, a link, its DHT record: HR005), unless the caller gave its own.
  if (attempt->request.advertised_relays.empty() || attempt->relays_from_book) {
    MeshConnectivity* connectivity = nullptr;
    {
      std::lock_guard lock(mu_);
      connectivity = connectivity_;
    }
    if (connectivity) {
      attempt->request.advertised_relays = connectivity->PeerRelaysOnLane(peer_id);
      attempt->relays_from_book = !attempt->request.advertised_relays.empty();
    }
  }
  const bool relays_named = !attempt->request.advertised_relays.empty();
  // ExistingLinkOnly finds no address of its own: a lookup would register one for a peer it may not reach. Named
  // relays come before a lookup (HR005): the lookup is for when they and the addresses fail.
  const bool look_up = !attempt->looked_up && !attempt->asked_early && !ExistingLinkOnly(attempt->request) &&
                       !relays_named && ShouldLookUp(peer_id, attempt->request.role);
  // A peer booked alone (BookBehind) is dialled at its booked address at once, and looked up beside the reach: a found
  // record cuts that dial and the reach goes where it says (docs/PEER_REACH.md § 4.2c).
  const bool look_up_beside = look_up && BookedAlone(peer_id);
  if (look_up && !look_up_beside) {
    // No address for the peer: ask the DHT first (what a product did before an invite), then go on either way.
    attempt->looked_up = true;
    attempt->asked_early = true;
    MeshConnectivity* connectivity = nullptr;
    {
      std::lock_guard lock(mu_);
      connectivity = connectivity_;
    }
    auto looked = [weak = weak_from_this(), attempt](const MeshConnectivity::PeerLookUp& found) {
      if (auto self = weak.lock()) {
        // Not looked at (refused here): no lookup for this open yet, so a miss may still ask (docs/DHT.md § 8.4).
        attempt->looked_up = !found.not_looked;
        if (found.known) {
          self->RankHelperAsCarrier(attempt, found.helper);
        }
        self->OpenOnLane(attempt);
      }
    };
    connectivity->LookUpPeerFound(peer_id, std::move(looked));
    return;
  }
  if (attempt->request.mode == PeerReachMode::Reach && !relays_named && NothingToTry(peer_id)) {
    // Nothing to try is a miss already: AfterMiss looks the peer up now (as does Early, when its lookup was refused).
    // No address in the dial book is the miss itself: nothing was dialled.
    attempt->none_booked = true;
    if (LookUpAfterMiss(attempt, PeerReachCoordinator::Failure::Of(PeerReachCoordinator::Err::NoEndpoint,
                                                                   "mesh port: no address for the peer, and no relay "
                                                                   "or introducer to find it through"))) {
      return;
    }
    // The reach would try its circuit and punch, miss both at once, then wait out its budget for the peer to call.
    Forget(attempt);
    (void)attempt->Answer(Fail(PortOpenErr::NoAddress,
                               "mesh port: no address for the peer, and no relay or introducer to find it through "
                               "[NoEndpoint]"));
    return;
  }
  reaches_started_.fetch_add(1, std::memory_order_relaxed);
  if (attempt->reach_started_ms == 0) {
    attempt->reach_started_ms = PeerReachRecord::NowMs();
  }
  const PeerReachId id = reach->Ensure(
      attempt->request,
      [weak = weak_from_this(), attempt](PeerReachCoordinator::ReachRoe reached, PeerReachCoordinator::DialsSeen seen) {
        if (attempt->answered.load(std::memory_order_acquire)) {
          return;
        }
        attempt->none_booked = seen.none_booked;
        auto self = weak.lock();
        if (!self) {
          (void)attempt->Answer(Gone());
          return;
        }
        attempt->miss_watch.reset();
        if (!reached) {
          self->OnReachMissed(attempt, reached.error());
          return;
        }
        attempt->reached = true;
        self->OpenThroughAmp(attempt);
      });
  if (!attempt->reached && !attempt->answered.load(std::memory_order_acquire)) {
    attempt->reach_id = id;
    if (look_up_beside) {
      LookUpBeside(attempt, /*booked_alone=*/true);
    } else {
      WatchDialMiss(attempt);
    }
  }
}

void MeshPort::OnReachMissed(const AttemptPtr& attempt, const PeerReachCoordinator::Failure& failure) {
  if (LookUpAfterMiss(attempt, failure)) {
    return; // the addresses and relays given failed: one lookup for a fresh record, then one more reach
  }
  Forget(attempt);
  // The lookup beside the reach found nothing newer: said as the lookup after the reach says it (LookUpAfterMiss).
  const bool nothing_newer = attempt->beside == Attempt::Beside::NothingNewer;
  (void)attempt->Answer(
      Fail(PortOpenErrOf(failure.GetCode()), failure.message + " [" + PeerReachErrName(failure.GetCode()) + "]" +
                                                 (nothing_newer ? " (the DHT holds nothing newer)" : "")));
}

void MeshPort::WatchDialMiss(const AttemptPtr& attempt) {
  MeshConnectivity* connectivity = nullptr;
  {
    std::lock_guard lock(mu_);
    connectivity = connectivity_;
  }
  if (attempt->looked_up || attempt->request.mode != PeerReachMode::Reach || !connectivity ||
      connectivity->HopPolicy()->DhtLookupInForce() == MeshDhtLookup::Off) {
    return;
  }
  // Told on the io lane: the lookup starts on this one, if the reach still runs then.
  // The attempt holds the watch: the watch holds the attempt weakly.
  attempt->miss_watch = connectivity->WatchDialMiss(
      attempt->peer_id, [weak = weak_from_this(), watched = std::weak_ptr<Attempt>(attempt)]() {
        if (auto self = weak.lock()) {
          self->lane_->Post([weak = std::weak_ptr<MeshPort>(self), watched]() {
            auto port = weak.lock();
            auto attempt = watched.lock();
            if (port && attempt) {
              port->LookUpBeside(attempt);
            }
          });
        }
      });
}

void MeshPort::LookUpBeside(const AttemptPtr& attempt, const bool booked_alone) {
  attempt->miss_watch.reset();
  if (attempt->answered.load(std::memory_order_acquire) || attempt->looked_up || attempt->reach_id == 0 ||
      attempt->reached || HeldByAudience(attempt->peer_id, attempt->request.role)) {
    return; // answered, looked up already, the reach is over, or the peer is outside the audience
  }
  MeshConnectivity* connectivity = nullptr;
  {
    std::lock_guard lock(mu_);
    connectivity = connectivity_;
  }
  if (!connectivity) {
    return;
  }
  attempt->looked_up = true;
  attempt->beside = Attempt::Beside::Pending;
  // A fresh record cuts a dial to an address it does not name, and the reach's next dial goes where it says
  // (docs/PEER_REACH.md § 4.4); the reach goes on meanwhile.
  // Beside the reach, its relays are still to come: only the dial that failed was tried. A peer booked alone has none
  // of its own addresses in the dial book: the record registered last was not dialled either.
  connectivity->LookUpPeerAfterMiss(
      attempt->peer_id, MeshConnectivity::ReachTried{attempt->reach_started_ms, {}, booked_alone},
      [weak = weak_from_this(), attempt](const MeshConnectivity::PeerLookUp& found) {
        auto self = weak.lock();
        if (!self) {
          (void)attempt->Answer(Gone());
          return;
        }
        if (found.not_looked || found.nobody_answered) {
          // Refused here (docs/DHT.md § 8.4), or answered by nobody (this host's own way out may be what failed):
          attempt->looked_up = false; // handed back, once (the watch is gone): the lookup at the reach's end walks
          attempt->beside = Attempt::Beside::None;
        } else {
          attempt->beside = found.known           ? Attempt::Beside::Found
                            : found.nothing_newer ? Attempt::Beside::NothingNewer
                                                  : Attempt::Beside::Spent;
          if (found.known) {
            self->RankHelperAsCarrier(attempt, found.helper);
          }
        }
        if (auto failure = std::exchange(attempt->failed_meanwhile, std::nullopt)) {
          self->OnReachMissed(attempt, *failure); // the reach missed while the lookup was out
        }
      });
}

PeerLinkKind MeshPort::KindOf(const std::string& peer_id, const pp::amp::LinkHandle link) const {
  // Under the lock, as NowMs: the mesh is alive until a detach clears it (a read of the published link state).
  std::lock_guard lock(mu_);
  if (!mesh_ || !MeshHostInternal::Amp(*mesh_)) {
    return PeerLinkKind::Unknown;
  }
  for (const auto& snap : MeshHostInternal::Amp(*mesh_)->Runtime().LinksOfPeer(peer_id)) {
    if (snap.handle == link) {
      if (snap.transport == pp::amp::TransportClass::Carrier) {
        return PeerLinkKind::Relayed;
      }
      return snap.path_kind == pp::amp::LinkPathKind::Punched ? PeerLinkKind::Punched : PeerLinkKind::Direct;
    }
  }
  return PeerLinkKind::Unknown;
}

std::optional<pp::amp::LinkHandle> MeshPort::ConnectedLinkOf(const std::string& peer_id) const {
  std::lock_guard lock(mu_);
  if (!mesh_ || !MeshHostInternal::Amp(*mesh_)) {
    return std::nullopt;
  }
  return MeshHostInternal::Amp(*mesh_)->Runtime().ConnectedLinkFor(peer_id);
}

std::optional<pp::amp::LinkHandle> MeshPort::RelayedLinkOf(const std::string& peer_id) const {
  std::lock_guard lock(mu_);
  if (!mesh_ || !MeshHostInternal::Amp(*mesh_)) {
    return std::nullopt;
  }
  for (const auto& snap : MeshHostInternal::Amp(*mesh_)->Runtime().LinksOfPeer(peer_id)) {
    if (snap.transport == pp::amp::TransportClass::Carrier) {
      return snap.handle;
    }
  }
  return std::nullopt;
}

void MeshPort::OpenThroughAmp(const AttemptPtr& attempt) {
  std::shared_ptr<pp::amp::ProtocolPort> amp;
  {
    std::lock_guard lock(mu_);
    amp = amp_;
  }
  if (!amp) {
    Forget(attempt);
    (void)attempt->Answer(Rewired());
    return;
  }
  auto opened_cb = [weak = weak_from_this(), attempt](PortOpenRoe opened) {
    if (!opened) {
      if (attempt->Answer(std::move(opened.error()))) {
        if (auto self = weak.lock()) {
          self->Forget(attempt);
        }
      }
      return;
    }
    auto self = weak.lock();
    MeshPortChannel channel{std::move(opened.value()), PeerLinkKind::Unknown};
    if (self) {
      channel.kind = self->KindOf(channel.channel.peer_id, channel.channel.link);
    }
    std::shared_ptr<pp::amp::ChannelSession> session = channel.channel.session;
    if (!attempt->Answer(std::move(channel))) {
      if (session) {
        session->Reset(); // answered already (the deadline, a detach): nobody holds this channel
      }
      return;
    }
    if (self) {
      self->Forget(attempt);
    }
  };
  const auto remaining = std::chrono::milliseconds(std::max<int64_t>(attempt->deadline_ms - NowMs(), 0));
  if (attempt->link) {
    amp->Open(*attempt->link, attempt->cls.value_or(policies_.front().cls), remaining, std::move(attempt->handlers),
              std::move(opened_cb));
    return;
  }
  if (attempt->request.exclude_direct && !ExistingLinkOnly(attempt->request)) {
    // Relay-only: on the relayed link the reach settled on, never the direct one Amp's open by PeerId would prefer.
    const auto relayed = RelayedLinkOf(attempt->peer_id);
    if (!relayed) {
      Forget(attempt);
      (void)attempt->Answer(Fail(PortOpenErr::Unreachable, "mesh port: no relayed link to the peer (exclude_direct)"));
      return;
    }
    amp->Open(*relayed, attempt->cls.value_or(policies_.front().cls), remaining, std::move(attempt->handlers),
              std::move(opened_cb));
    return;
  }
  const std::string& key = attempt->peer_id;
  if (!ExistingLinkOnly(attempt->request) && HeldByAudience(key, attempt->request.role)) {
    // A peer outside the audience: on the link the reach settled on, taken here on the lane, as ExistingLinkOnly
    // opens (an open by key dials when no link is up). A link that went meanwhile answers LinkGone; nothing dials.
    const auto link = ConnectedLinkOf(key);
    if (!link) {
      Forget(attempt);
      (void)attempt->Answer(Fail(PortOpenErr::LinkGone,
                                 "mesh port: the peer's link went before the open (outside "
                                 "the direct-connections audience: no dial)"));
      return;
    }
    if (attempt->cls) {
      amp->Open(*link, *attempt->cls, remaining, std::move(attempt->handlers), std::move(opened_cb));
    } else {
      amp->Open(*link, remaining, std::move(attempt->handlers), std::move(opened_cb));
    }
    return;
  }
  if (ExistingLinkOnly(attempt->request)) {
    // On the link up now, taken here on the lane: Amp's open on a link starts no dial. A link that goes before the
    // channel opens answers as one that went before this check. The channel stays on that link.
    const auto link = ConnectedLinkOf(key);
    if (!link) {
      Forget(attempt);
      (void)attempt->Answer(ExistingLinkWent());
      return;
    }
    auto on_link = [opened_cb = std::move(opened_cb)](PortOpenRoe opened) mutable {
      if (!opened && opened.error().GetCode() == PortOpenErr::LinkGone) {
        opened_cb(ExistingLinkWent());
        return;
      }
      opened_cb(std::move(opened));
    };
    if (attempt->cls) {
      amp->Open(*link, *attempt->cls, remaining, std::move(attempt->handlers), std::move(on_link));
    } else {
      amp->Open(*link, remaining, std::move(attempt->handlers), std::move(on_link));
    }
    return;
  }
  // By the peer's key, never by the link the reach found: Amp opens on the peer's Connected link (OpenChannel's rule),
  // so a channel opened while relayed stays on its link when a direct one lands, and the next open goes direct.
  if (attempt->cls) {
    amp->Open(key, *attempt->cls, remaining, std::move(attempt->handlers), std::move(opened_cb));
  } else {
    amp->Open(key, remaining, std::move(attempt->handlers), std::move(opened_cb));
  }
}

void MeshPort::Warm(const std::string& peer_id, const PeerReachRole role) {
  if (!lane_) {
    return;
  }
  lane_->Post([weak = weak_from_this(), peer_id, role]() {
    auto self = weak.lock();
    if (!self) {
      return;
    }
    const auto warm = [weak, peer_id]() {
      auto port = weak.lock();
      std::shared_ptr<pp::amp::ProtocolPort> amp;
      if (port) {
        std::lock_guard lock(port->mu_);
        amp = port->amp_;
      }
      if (amp) {
        amp->Warm(peer_id);
      }
    };
    MeshConnectivity* connectivity = nullptr;
    {
      std::lock_guard lock(self->mu_);
      connectivity = self->connectivity_;
    }
    if (connectivity && self->ShouldLookUp(peer_id, role)) {
      // No address yet: the DHT's first (Early alone), so the warm link has somewhere to go (a product's prefetch).
      connectivity->LookUpPeer(peer_id, [warm](bool /*known*/) { warm(); });
      return;
    }
    warm();
  });
}

void MeshPort::ClearWarm(const std::string& peer_id) {
  if (!lane_) {
    return;
  }
  lane_->Post([weak = weak_from_this(), peer_id]() {
    auto self = weak.lock();
    std::shared_ptr<pp::amp::ProtocolPort> amp;
    if (self) {
      std::lock_guard lock(self->mu_);
      amp = self->amp_;
    }
    if (amp) {
      amp->ClearWarm(peer_id);
    }
  });
}

void MeshPort::Detach() {
  std::shared_ptr<pp::amp::ProtocolPort> amp;
  std::unordered_set<AttemptPtr> pending;
  {
    std::lock_guard lock(mu_);
    if (detached_) {
      return;
    }
    detached_ = true;
    connectivity_ = nullptr;
    mesh_ = nullptr;
    amp = std::move(amp_);
    pending.swap(pending_);
  }
  reach_.reset(); // before the objects it dials through are replaced; its pending callbacks are dropped
  amp.reset();    // stops serving (Amp's port goes with the runtime it was made from)
  for (const auto& attempt : pending) {
    (void)attempt->Answer(Rewired());
  }
}

} // namespace pp::mesh
