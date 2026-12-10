#include "mesh/connectivity/MeshPort.h"
#include "mesh/host/MeshHostInternal.h"

#include "amp/link/AmpRuntime.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/MeshHost.h"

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

/** ExistingLinkOnly and DialOnly: the transports' modes, with no path of their own to build. */
bool IsNarrow(const PeerReachMode mode) {
  return mode == PeerReachMode::ExistingLinkOnly || mode == PeerReachMode::DialOnly;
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
  /** The key Amp's open goes by (PeerOpenKey): `peer_id` unless an alias reached (PickOpenKey, on the lane). */
  std::string open_by;
  /** None: the port's first policy (Amp's Open without a class). */
  std::optional<pp::amp::ChannelClass> cls;
  pp::amp::PortHandlers handlers;

  /** The lane's: the reach in flight (0: none), whether it reached the peer, whether the DHT was asked. */
  PeerReachId reach_id = 0;
  bool reached = false;
  bool looked_up = false;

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
  // Built from the connectivity's own objects, as a product builds its reach (LabNode, comms' CallMediaPlane): they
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

bool MeshPort::IsConnected(const std::string& key) const {
  const auto guest = Guest();
  return guest && !key.empty() && guest->IsConnected(key);
}

bool MeshPort::IsReachable(const std::string& peer_id) const {
  const auto guest = Guest();
  return guest && !peer_id.empty() && guest->IsReachable(peer_id);
}

bool MeshPort::HasEndpoint(const std::string& key) const {
  return LinkSnapshot(key).has_endpoint;
}

std::optional<std::string> MeshPort::PreferredMultiaddr(const std::string& key) const {
  const auto guest = Guest();
  return guest && !key.empty() ? guest->PreferredMultiaddr(key) : std::nullopt;
}

pp::amp::PeerLinkSnapshot MeshPort::LinkSnapshot(const std::string& key) const {
  const auto guest = Guest();
  return guest && !key.empty() ? guest->GetLinkSnapshot(key) : pp::amp::PeerLinkSnapshot{};
}

bool MeshPort::Reaches(const std::string& key, const PeerReachMode mode) const {
  const auto guest = Guest();
  if (!guest || key.empty()) {
    return false;
  }
  if (guest->IsConnected(key)) {
    return true;
  }
  // A peer the open may not dial (ExistingLinkOnly) reaches only on a link that is up: an address it holds discloses
  // nothing, and is no way in (comms' DisclosureGatedPeerLinks reads it so).
  return mode != PeerReachMode::ExistingLinkOnly &&
         (guest->IsReachable(key) || guest->GetLinkSnapshot(key).has_endpoint);
}

void MeshPort::PickOpenKey(const AttemptPtr& attempt) const {
  attempt->open_by = attempt->peer_id;
  if (attempt->request.open_key != PeerOpenKey::FirstAliasThatReaches) {
    return;
  }
  for (const std::string& key : attempt->request.keys) {
    if (key != attempt->peer_id && Reaches(key, attempt->request.mode)) {
      attempt->open_by = key;
      break;
    }
  }
  if (attempt->open_by == attempt->peer_id || !IsNarrow(attempt->request.mode)) {
    return; // a Reach or Await settles on the PeerId's link (its circuit and punch target the PeerId); the open goes
            // by the alias after
  }
  // A narrow reach dials (or finds) the key the open goes by: it leads the keys.
  std::vector<std::string> keys{attempt->open_by};
  for (const std::string& key : attempt->request.keys) {
    if (key != attempt->open_by) {
      keys.push_back(key);
    }
  }
  attempt->request.keys = std::move(keys);
}

bool MeshPort::ShouldLookUp(const std::string& peer_id) const {
  MeshConnectivity* connectivity = nullptr;
  {
    std::lock_guard lock(mu_);
    connectivity = connectivity_;
  }
  if (!connectivity || !connectivity->HopPolicy()->dht_peer_lookup) {
    return false;
  }
  IDialRegistry* dial = connectivity->Dial();
  return dial && !dial->IsDialable(peer_id) && !dial->IsConnected(peer_id);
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
  if (attempt->open_by.empty()) {
    PickOpenKey(attempt);
  }
  // The narrow modes find no address of their own: a lookup would register one the transport never had.
  if (!attempt->looked_up && !IsNarrow(attempt->request.mode) && ShouldLookUp(peer_id)) {
    // No address for the peer: ask the DHT first (what a product did before an invite), then go on either way.
    attempt->looked_up = true;
    MeshConnectivity* connectivity = nullptr;
    {
      std::lock_guard lock(mu_);
      connectivity = connectivity_;
    }
    connectivity->LookUpPeer(peer_id, [weak = weak_from_this(), attempt](bool /*known*/) {
      if (auto self = weak.lock()) {
        self->OpenOnLane(attempt);
      }
    });
    return;
  }
  if (attempt->request.mode == PeerReachMode::Reach && NothingToTry(peer_id)) {
    // The reach would try its circuit and punch, miss both at once, then wait out its budget for the peer to call.
    Forget(attempt);
    (void)attempt->Answer(Fail(PortOpenErr::NoAddress,
                               "mesh port: no address for the peer, and no relay or introducer to find it through "
                               "[NoEndpoint]"));
    return;
  }
  const PeerReachId id =
      reach->Ensure(attempt->request, [weak = weak_from_this(), attempt](PeerReachCoordinator::ReachRoe reached) {
        if (attempt->answered.load(std::memory_order_acquire)) {
          return;
        }
        auto self = weak.lock();
        if (!self) {
          (void)attempt->Answer(Gone());
          return;
        }
        if (!reached) {
          const auto& failure = reached.error();
          self->Forget(attempt);
          (void)attempt->Answer(Fail(PortOpenErrOf(failure.GetCode()),
                                     failure.message + " [" + PeerReachErrName(failure.GetCode()) + "]"));
          return;
        }
        attempt->reached = true;
        self->OpenThroughAmp(attempt);
      });
  if (!attempt->reached && !attempt->answered.load(std::memory_order_acquire)) {
    attempt->reach_id = id;
  }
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
  if (attempt->request.exclude_direct && !IsNarrow(attempt->request.mode)) {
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
  // By the peer's key, never by the link the reach found: Amp opens on the peer's Connected link (OpenChannel's rule),
  // so a channel opened while relayed stays on its link when a direct one lands, and the next open goes direct.
  // The narrow modes stay on what their reach found: an ExistingLinkOnly open whose link went is not dialed again.
  const std::string& key = attempt->open_by.empty() ? attempt->peer_id : attempt->open_by;
  if (attempt->request.mode == PeerReachMode::ExistingLinkOnly && !IsConnected(key)) {
    Forget(attempt);
    (void)attempt->Answer(Fail(PortOpenErr::NoAddress, "mesh port: the link to the peer went (existing link only)"));
    return;
  }
  if (attempt->cls) {
    amp->Open(key, *attempt->cls, remaining, std::move(attempt->handlers), std::move(opened_cb));
  } else {
    amp->Open(key, remaining, std::move(attempt->handlers), std::move(opened_cb));
  }
}

void MeshPort::Warm(const std::string& peer_id) {
  if (!lane_) {
    return;
  }
  lane_->Post([weak = weak_from_this(), peer_id]() {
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
    if (connectivity && self->ShouldLookUp(peer_id)) {
      // No address yet: the DHT's first, so the warm link has somewhere to go (a product's prefetch before an invite).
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
