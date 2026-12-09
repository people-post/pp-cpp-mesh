#include "mesh/connectivity/MeshPort.h"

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

PortOpenRoe Fail(const PortOpenErr err, std::string message) {
  return PortOpenFailure::Of(err, std::move(message));
}

PortOpenRoe Rewired() {
  return Fail(PortOpenErr::LinkGone, "mesh port: the mesh was rewired (make a new port)");
}

PortOpenRoe Gone() {
  return Fail(PortOpenErr::LinkGone, "mesh port: the port is gone");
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
  Attempt(pp::amp::PortOpenCb cb, std::shared_ptr<pp::SerialExecutor> on) : done(std::move(cb)), lane(std::move(on)) {}
  pp::amp::PortOpenCb done;
  const std::shared_ptr<pp::SerialExecutor> lane;
  std::atomic<bool> answered{false};
  std::atomic<pp::SerialExecutor::TimerId> deadline_timer{0};
  /** Amp clock. Set before the attempt is posted. */
  int64_t deadline_ms = 0;
  /** The lane's: the reach in flight (0: none), and whether it reached the peer. */
  PeerReachId reach_id = 0;
  bool reached = false;

  /** False when it was answered already. */
  bool Answer(PortOpenRoe result) {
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
                   std::shared_ptr<pp::SerialExecutor> lane, std::string protocol_id, pp::amp::ChannelPolicy policy)
    : protocol_id_(std::move(protocol_id)),
      policy_(std::move(policy)),
      lane_(std::move(lane)),
      connectivity_(&connectivity),
      mesh_(&mesh),
      amp_(std::move(amp)) {}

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
  return mesh_ && mesh_->Amp() ? mesh_->Amp()->Runtime().NowMs() : 0;
}

void MeshPort::Forget(const AttemptPtr& attempt) {
  std::lock_guard lock(mu_);
  pending_.erase(attempt);
}

void MeshPort::Open(const std::string& peer_id, const std::chrono::milliseconds within, pp::amp::PortHandlers handlers,
                    pp::amp::PortOpenCb done) {
  auto attempt = std::make_shared<Attempt>(std::move(done), lane_);
  bool wired = false;
  {
    std::lock_guard lock(mu_);
    if (!detached_ && lane_ && mesh_ && mesh_->Amp()) {
      attempt->deadline_ms = mesh_->Amp()->Runtime().NowMs() + std::max<int64_t>(within.count(), 0);
      pending_.insert(attempt);
      wired = true;
    }
  }
  if (!wired) {
    (void)attempt->Answer(Rewired());
    return;
  }
  // The deadline: whatever is under way (the reach, or Amp's open) is undone when it passes.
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
  lane_->Post([weak = weak_from_this(), attempt, peer_id, handlers = std::move(handlers)]() mutable {
    auto self = weak.lock();
    if (!self) {
      (void)attempt->Answer(Gone());
      return;
    }
    self->OpenOnLane(attempt, peer_id, std::move(handlers));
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
  pp::amp::AmpStack* amp = mesh->Amp();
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

void MeshPort::OpenOnLane(const AttemptPtr& attempt, const std::string& peer_id, pp::amp::PortHandlers handlers) {
  if (attempt->answered.load(std::memory_order_acquire)) {
    return;
  }
  PeerReachCoordinator* reach = Reach();
  if (!reach) {
    Forget(attempt);
    (void)attempt->Answer(Rewired());
    return;
  }
  if (NothingToTry(peer_id)) {
    // The reach would try its circuit and punch, miss both at once, then wait out its budget for the peer to call.
    Forget(attempt);
    (void)attempt->Answer(Fail(PortOpenErr::NoAddress,
                               "mesh port: no address for the peer, and no relay or introducer to find it through "
                               "[NoEndpoint]"));
    return;
  }
  PeerReachRequest request;
  request.keys = {peer_id};
  const PeerReachId id =
      reach->Ensure(std::move(request), [weak = weak_from_this(), attempt, peer_id, handlers = std::move(handlers)](
                                            PeerReachCoordinator::ReachRoe reached) mutable {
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
        self->OpenThroughAmp(attempt, peer_id, std::move(handlers));
      });
  if (!attempt->reached && !attempt->answered.load(std::memory_order_acquire)) {
    attempt->reach_id = id;
  }
}

void MeshPort::OpenThroughAmp(const AttemptPtr& attempt, const std::string& peer_id, pp::amp::PortHandlers handlers) {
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
  // By the peer's key, never by the link the reach found: Amp opens on the peer's Connected link (OpenChannel's rule),
  // so a channel opened while relayed stays on its link when a direct one lands, and the next open goes direct.
  const int64_t remaining = std::max<int64_t>(attempt->deadline_ms - NowMs(), 0);
  amp->Open(peer_id, std::chrono::milliseconds(remaining), std::move(handlers),
            [weak = weak_from_this(), attempt](PortOpenRoe opened) {
              std::shared_ptr<pp::amp::ChannelSession> session = opened ? opened.value().session : nullptr;
              if (!attempt->Answer(std::move(opened))) {
                if (session) {
                  session->Reset(); // answered already (the deadline, a detach): nobody holds this channel
                }
                return;
              }
              if (auto self = weak.lock()) {
                self->Forget(attempt);
              }
            });
}

void MeshPort::Warm(const std::string& peer_id) {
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
      amp->Warm(peer_id);
    }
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
