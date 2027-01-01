#include "mesh/host/MeshPorts.h"
#include "mesh/host/ChatPeerLinks.h"

#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/NamedTask.h"
#include "amp/link/Types.h"
#include "common/Logger.h"
#include "mesh/host/AmpLinkErr.h"
#include "mesh/shared/AmpChannelOpen.h"
#include "common/LogText.h"
#include "mesh/shared/LogKey.h"

#include <chrono>
#include <mutex>
#include <unordered_map>

namespace pp::mesh {

namespace {

logging::Logger& MeshPortsLog() {
  static logging::Logger log = logging::getLogger("MeshPorts");
  return log;
}

MeshPeerLinkPhase ToPhase(pp::amp::PeerLinkPhase phase) {
  switch (phase) {
    case pp::amp::PeerLinkPhase::Unavailable:
      return MeshPeerLinkPhase::Unavailable;
    case pp::amp::PeerLinkPhase::Idle:
      return MeshPeerLinkPhase::Idle;
    case pp::amp::PeerLinkPhase::Dialing:
      return MeshPeerLinkPhase::Dialing;
    case pp::amp::PeerLinkPhase::Handshaking:
      return MeshPeerLinkPhase::Handshaking;
    case pp::amp::PeerLinkPhase::Connected:
      return MeshPeerLinkPhase::Connected;
    case pp::amp::PeerLinkPhase::Backoff:
      return MeshPeerLinkPhase::Backoff;
  }
  return MeshPeerLinkPhase::Unavailable;
}

IChatPeerLinks::LinkRoe ToLinkRoe(const pp::amp::LinkRoe& result) {
  if (result) {
    return {};
  }
  return IChatPeerLinks::LinkRoe::error(ToMeshLinkFailure(result.error()));
}

IChatPeerLinks::ChannelRoe ToChannelRoe(const pp::amp::ChannelRoe& result) {
  if (result) {
    return *result;
  }
  return IChatPeerLinks::ChannelRoe::error(ToMeshLinkFailure(result.error()));
}

// IChatPeerLinks::Err is Amp's LinkErr, code for code (MeshPorts.h keeps Amp's link headers out of
// feature code, so it is its own enum): each value is Amp's up to Generic — so neither has a code the other lacks
// between them. Amp's Yielded (after Generic) has none here: no chat link is yielding work, so none is ever told it.
// ToMeshLinkErr below names every Amp code, so one Amp adds fails the build there.
#define PP_MESH_SAME_LINK_ERR(name)                                                                              \
  static_assert(static_cast<int32_t>(IChatPeerLinks::Err::name) == static_cast<int32_t>(pp::amp::LinkErr::name), \
                "IChatPeerLinks::Err::" #name " is not Amp's LinkErr::" #name)
PP_MESH_SAME_LINK_ERR(Ok);
PP_MESH_SAME_LINK_ERR(EndpointNotRegistered);
PP_MESH_SAME_LINK_ERR(DialInBackoff);
PP_MESH_SAME_LINK_ERR(TooManyConcurrentDials);
PP_MESH_SAME_LINK_ERR(MaxLinksReached);
PP_MESH_SAME_LINK_ERR(AssociationNotReady);
PP_MESH_SAME_LINK_ERR(LinkNotFound);
PP_MESH_SAME_LINK_ERR(NestedCarrierIncomplete);
PP_MESH_SAME_LINK_ERR(DialTimeout);
PP_MESH_SAME_LINK_ERR(HandshakeFailed);
PP_MESH_SAME_LINK_ERR(TransportFailed);
PP_MESH_SAME_LINK_ERR(DualDialLost);
PP_MESH_SAME_LINK_ERR(ChannelOpenFailed);
PP_MESH_SAME_LINK_ERR(VersionMismatch);
PP_MESH_SAME_LINK_ERR(Generic);
#undef PP_MESH_SAME_LINK_ERR

} // namespace

// No `default:` — and a missing case is an error, not a warning, on every compiler — so a code Amp adds cannot
// fall through to Generic unnoticed (the way VersionMismatch once did).
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wswitch"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(1 : 4062) // off by default: on, and an error
#pragma warning(error : 4062)
#endif
IChatPeerLinks::Err ToMeshLinkErr(const pp::amp::LinkErr code) {
  using Amp = pp::amp::LinkErr;
  using Mesh = IChatPeerLinks::Err;
  switch (code) {
    case Amp::Ok:
      return Mesh::Ok;
    case Amp::EndpointNotRegistered:
      return Mesh::EndpointNotRegistered;
    case Amp::DialInBackoff:
      return Mesh::DialInBackoff;
    case Amp::TooManyConcurrentDials:
      return Mesh::TooManyConcurrentDials;
    case Amp::MaxLinksReached:
      return Mesh::MaxLinksReached;
    case Amp::AssociationNotReady:
      return Mesh::AssociationNotReady;
    case Amp::LinkNotFound:
      return Mesh::LinkNotFound;
    case Amp::NestedCarrierIncomplete:
      return Mesh::NestedCarrierIncomplete;
    case Amp::DialTimeout:
      return Mesh::DialTimeout;
    case Amp::HandshakeFailed:
      return Mesh::HandshakeFailed;
    case Amp::TransportFailed:
      return Mesh::TransportFailed;
    case Amp::DualDialLost:
      return Mesh::DualDialLost;
    case Amp::ChannelOpenFailed:
      return Mesh::ChannelOpenFailed;
    case Amp::VersionMismatch:
      return Mesh::VersionMismatch;
    case Amp::Generic:
      return Mesh::Generic;
    case Amp::Yielded: // never for a chat link (no yielding work): the nearest, this host's dials are busy
      return Mesh::TooManyConcurrentDials;
  }
  return Mesh::Generic; // not an Amp enumerator
}
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

IChatPeerLinks::Failure ToMeshLinkFailure(const pp::amp::LinkFailure& failure) {
  return IChatPeerLinks::Failure::Of(ToMeshLinkErr(failure.GetCode()), failure.message);
}

MeshPeerLinkSnapshot ToMeshPeerLinkSnapshot(const pp::amp::PeerLinkSnapshot& snap) {
  MeshPeerLinkSnapshot out;
  out.phase = ToPhase(snap.phase);
  out.backoff_remaining = snap.backoff_remaining;
  out.detail = snap.detail;
  out.has_endpoint = snap.has_endpoint;
  out.has_own_endpoint = snap.has_own_endpoint;
  out.carrier_backed = snap.carrier_backed;
  out.multiaddr = snap.multiaddr;
  return out;
}

bool IsAdpMultiaddr(const std::string& multiaddr) {
  return static_cast<bool>(pp::amp::ParseAdpMultiaddr(multiaddr));
}

std::optional<std::string> PeerIdFromAdpMultiaddr(const std::string& multiaddr) {
  if (auto parsed = pp::amp::ParseAdpMultiaddr(multiaddr)) {
    if (!parsed->peer_id.empty()) {
      return parsed->peer_id;
    }
  }
  return std::nullopt;
}

/** A multiaddr the dial book takes (Amp's own check: it parses as an ADP multiaddr). */
Roe<void> CheckEndpoint(const std::string& multiaddr) {
  if (auto parsed = pp::amp::ParseAdpMultiaddr(multiaddr); !parsed) {
    return parsed.error();
  }
  return {};
}

/** Multiaddrs the dial book takes: at least one parses (Amp's own check, with its message). */
Roe<void> CheckEndpoints(const std::vector<std::string>& multiaddrs) {
  for (const std::string& ma : multiaddrs) {
    if (pp::amp::ParseAdpMultiaddr(ma)) {
      return {};
    }
  }
  return Error("amp dial book: no parseable multiaddrs");
}

std::optional<uint16_t> UdpPortFromAdpMultiaddr(const std::string& multiaddr) {
  if (auto parsed = pp::amp::ParseAdpMultiaddr(multiaddr)) {
    return parsed->endpoint.port;
  }
  return std::nullopt;
}

/**
 * Amp's link plane is mutated under AmpRuntime::io_mu_ (Drive / PostToIo).
 * Lock the same mutex for every façade call so Coordinator/UI reads cannot race
 * FinishDial / ScheduleDropLink (dogfooding).
 */
class AmpChatPeerLinks final : public IChatPeerLinks {
public:
  explicit AmpChatPeerLinks(pp::amp::AmpRuntime& runtime) : runtime_(runtime) {}

  // Calls that answer by callback, or not at all, never wait for a drive turn off the lane: they run
  // at once on the driver's thread and are posted from any other. A posted call captures only the runtime: a post the
  // runtime drops (Stop) never runs. Registration is answered at once (the dial book's check) and
  // posted. Reads, binding a channel and protocol handlers still take the io lock: a read answers now; a handler set or
  // removed is in force when the call returns.

  std::optional<std::string> PreferredMultiaddr(const std::string& peer_id) const override {
    return runtime_.WithIoLock([&] { return runtime_.PreferredMultiaddr(peer_id); });
  }

  std::optional<std::string> HeldMultiaddr(const std::string& peer_id) const override {
    return runtime_.WithIoLock([&] { return runtime_.HeldMultiaddr(peer_id); });
  }

  Roe<void> RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    return RegisterOne(peer_key, multiaddr, pp::amp::AddressProof::Proved);
  }

  Roe<void> RegisterUnprovenEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    return RegisterOne(peer_key, multiaddr, pp::amp::AddressProof::Unproven);
  }

  Roe<void> RegisterEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs) override {
    return Register(peer_key, multiaddrs, pp::amp::AddressProof::Proved);
  }

  Roe<void> RegisterUnprovenEndpoints(const std::string& peer_key,
                                      const std::vector<std::string>& multiaddrs) override {
    return Register(peer_key, multiaddrs, pp::amp::AddressProof::Unproven);
  }

  Roe<bool> AppendEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    return runtime_.WithIoLock([&] { return runtime_.AppendEndpoint(peer_key, multiaddr); });
  }

  bool RemoveEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    return runtime_.WithIoLock([&] { return runtime_.RemoveEndpoint(peer_key, multiaddr); });
  }

  bool KeepEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    return runtime_.WithIoLock([&] { return runtime_.KeepEndpoint(peer_key, multiaddr); });
  }

  void EnsureAssociation(const std::string& peer_key, LinkCb on_complete) override {
    OnLane("ensure an association", [&runtime = runtime_, peer_key, on_complete = std::move(on_complete)] {
      runtime.EnsureAssociation(peer_key, [on_complete](pp::amp::LinkRoe result) { on_complete(ToLinkRoe(result)); });
    });
  }

  void OpenChannel(const std::string& peer_key, const std::string& protocol_id, pp::amp::ChannelPolicy policy,
                   ChannelCb on_complete) override {
    OnLane("open a channel", [&runtime = runtime_, peer_key, protocol_id, policy = std::move(policy),
                              on_complete = std::move(on_complete)] {
      runtime.OpenChannel(peer_key, protocol_id, policy,
                          [on_complete](pp::amp::ChannelRoe result) { on_complete(ToChannelRoe(result)); });
    });
  }

  void EstablishNestedOverCarrier(const std::string& peer_key, std::shared_ptr<pp::amp::ChannelSession> carrier,
                                  bool initiator, LinkCb on_complete) override {
    OnLane("establish a nested link", [&runtime = runtime_, peer_key, carrier = std::move(carrier), initiator,
                                       on_complete = std::move(on_complete)] {
      runtime.EstablishNestedOverCarrier(peer_key, carrier, initiator,
                                         [on_complete](pp::amp::LinkRoe result) { on_complete(ToLinkRoe(result)); });
    });
  }

  void AddNestedCarrier(const std::string& peer_key, const pp::amp::TrafficTier tier,
                        std::shared_ptr<pp::amp::ChannelSession> carrier) override {
    OnLane("add a tier carrier", [&runtime = runtime_, peer_key, tier, carrier = std::move(carrier)] {
      if (carrier && !runtime.AddNestedCarrier(peer_key, tier, carrier)) {
        carrier->Close(); // no nested link to take it: the hop's bridge ends here
      }
    });
  }

  std::optional<bool> NestedPeerTakesCarrierTiers(const std::string& peer_key) override {
    return runtime_.WithIoLock([&] { return runtime_.NestedPeerTakesCarrierTiers(peer_key); });
  }

  void EnsureExistingAssociation(const std::string& peer_key, std::string refused, LinkCb on_complete) override {
    OnLane("ensure an existing association",
           [&runtime = runtime_, peer_key, refused = std::move(refused), on_complete = std::move(on_complete)] {
             if (!on_complete) {
               return;
             }
             // Checked where the link is used: no link, no dial. A link that is up answers, and nothing here dials.
             on_complete(runtime.IsConnected(peer_key) ? LinkRoe()
                                                       : LinkRoe(Failure::Of(Err::EndpointNotRegistered, refused)));
           });
  }

  void OpenChannelOnExistingLink(const std::string& peer_key, const std::string& protocol_id,
                                 pp::amp::ChannelPolicy policy, std::string refused, ChannelCb on_complete) override {
    OnLane("open a channel on an existing link",
           [&runtime = runtime_, peer_key, protocol_id, policy = std::move(policy), refused = std::move(refused),
            on_complete = std::move(on_complete)] {
             if (!runtime.IsConnected(peer_key)) {
               if (on_complete) {
                 on_complete(ChannelRoe(Failure::Of(Err::EndpointNotRegistered, refused)));
               }
               return;
             }
             runtime.OpenChannel(peer_key, protocol_id, policy,
                                 [on_complete](pp::amp::ChannelRoe result) { on_complete(ToChannelRoe(result)); });
           });
  }

  void SetProtocolHandler(const std::string& protocol_id, ProtocolHandler handler) override {
    runtime_.WithIoLock([&] { runtime_.SetProtocolHandler(protocol_id, std::move(handler)); });
  }

  void RemoveProtocolHandler(const std::string& protocol_id) override {
    runtime_.WithIoLock([&] { runtime_.RemoveProtocolHandler(protocol_id); });
  }

  MeshPeerLinkSnapshot GetLinkSnapshot(const std::string& peer_key) const override {
    return WithPending(peer_key,
                       runtime_.WithIoLock([&] { return ToMeshPeerLinkSnapshot(runtime_.GetLinkSnapshot(peer_key)); }));
  }

  pp::amp::LinkSnapshotEx SnapshotByPeerId(const std::string& peer_id) const override {
    return runtime_.WithIoLock([&] { return runtime_.SnapshotByPeerId(peer_id); });
  }

  bool IsConnected(const std::string& peer_key) const override {
    return runtime_.WithIoLock([&] { return runtime_.IsConnected(peer_key); });
  }

  // Anywhere but the lane, what the lane published (no io lock). On the lane the live state (its thread holds the lane:
  // no wait), so a callback right after a link came up sees it; and the live state too while nothing is published (a
  // host that does not publish, or before the first publish), so a reader is never told "unreachable" for want of one.
  MeshPeerLinkSnapshot PublishedLinkSnapshot(const std::string& peer_key) const override {
    if (const auto view = PublishedView()) {
      return WithPending(peer_key, ToMeshPeerLinkSnapshot(view->GetLinkSnapshot(peer_key)));
    }
    return GetLinkSnapshot(peer_key);
  }

  bool PublishedIsConnected(const std::string& peer_key) const override {
    if (const auto view = PublishedView()) {
      return view->IsConnected(peer_key);
    }
    return IsConnected(peer_key);
  }

  bool PublishedIsReachable(const std::string& peer_id) const override {
    if (const auto view = PublishedView()) {
      return view->IsReachable(peer_id);
    }
    return IsReachable(peer_id);
  }

  std::optional<std::string> PublishedPreferredMultiaddr(const std::string& peer_id) const override {
    if (auto pending = PendingMultiaddr(peer_id)) {
      return pending; // registered, not yet in the book: newer than either answer below
    }
    if (const auto view = PublishedView()) {
      return view->PreferredMultiaddr(peer_id);
    }
    return PreferredMultiaddr(peer_id);
  }

  std::optional<std::string> PublishedHeldMultiaddr(const std::string& peer_id) const override {
    if (auto pending = PendingMultiaddr(peer_id)) {
      return pending; // registered, not yet in the book: the key's own
    }
    if (const auto view = PublishedView()) {
      return view->HeldMultiaddr(peer_id);
    }
    return HeldMultiaddr(peer_id);
  }

  bool PublishedIsConnectedRelayed(const std::string& peer_id) const override {
    if (const auto view = PublishedView()) {
      return view->SnapshotCarrierConnected(peer_id);
    }
    return IsConnectedRelayed(peer_id);
  }

  bool PublishedIsConnectedDirect(const std::string& peer_key) const override {
    if (const auto view = PublishedView()) {
      return view->SnapshotAdpConnected(peer_key) ||
             (view->IsConnected(peer_key) && !view->GetLinkSnapshot(peer_key).carrier_backed);
    }
    return IChatPeerLinks::PublishedIsConnectedDirect(peer_key); // the live reads
  }

  bool IsConnectedRelayed(const std::string& peer_id) const override {
    return runtime_.WithIoLock([&] {
      const auto snap = runtime_.SnapshotByPeerId(peer_id, pp::amp::TransportClass::Carrier);
      return snap.transport == pp::amp::TransportClass::Carrier && snap.base.phase == pp::amp::PeerLinkPhase::Connected;
    });
  }

  bool IsReachable(const std::string& peer_id) const override {
    return runtime_.WithIoLock([&] { return runtime_.IsReachable(peer_id); });
  }

  void ClearWarm(const std::string& peer_key) override {
    OnLane("clear a link's warmth", [&runtime = runtime_, peer_key] { runtime.ClearWarm(peer_key); });
  }

  void MarkWarm(const std::string& peer_key) override {
    OnLane("mark a link warm", [&runtime = runtime_, peer_key] { runtime.MarkWarm(peer_key); });
  }

  void ClearDialBackoff(const std::string& peer_key) override {
    OnLane("clear a dial backoff", [&runtime = runtime_, peer_key] { runtime.ClearDialBackoff(peer_key); });
  }

  void AbortInflightDial(const std::string& peer_key) override {
    OnLane("abort a dial", [&runtime = runtime_, peer_key] { runtime.AbortInflightDial(peer_key); });
  }

  std::optional<pp::adp::IpEndpoint> InflightDirectDial(const std::string& peer_key) const override {
    const pp::amp::LinkSnapshotEx link = runtime_.SnapshotByDialKey(peer_key);
    const auto phase = link.base.phase;
    if ((phase != pp::amp::PeerLinkPhase::Dialing && phase != pp::amp::PeerLinkPhase::Handshaking) ||
        link.path_kind != pp::amp::LinkPathKind::Direct || link.base.carrier_backed) {
      return std::nullopt;
    }
    return link.remote;
  }

  void VerifyLink(const std::string& peer_key, const std::chrono::milliseconds heard_within,
                  std::function<void(bool alive)> done) override {
    OnLane("verify a link", [&runtime = runtime_, peer_key, heard_within, done = std::move(done)] {
      runtime.VerifyLink(peer_key, heard_within, done);
    });
  }

  void DropLink(const std::string& peer_key) override {
    // Amp schedules the drop on Tick (reason "requested" in the MeshLink log); both ends evict.
    OnLane("drop a link", [&runtime = runtime_, peer_key] {
      const size_t n = runtime.RequestDropLink(peer_key);
      if (n > 0) {
        MeshPortsLog().info << "amp link drop requested peer_key=" << LogKey(peer_key) << " links=" << n;
      }
    });
  }

  void WhenChannelOpen(const std::string& peer_key, uint32_t channel_id, int64_t deadline_ms,
                       std::function<void(bool ok)> done) override {
    // IChatPeerLinks contract: steady_clock epoch ms; Amp's wait takes what remains of it (AmpAwaitChannelOpen).
    OnLane("wait for a channel to open",
           [&runtime = runtime_, peer_key, channel_id, deadline_ms, done = std::move(done)] {
             const auto steady_deadline = std::chrono::steady_clock::time_point(std::chrono::milliseconds(deadline_ms));
             AmpAwaitChannelOpen(runtime, peer_key, channel_id, steady_deadline,
                                 [done](const pp::amp::ChannelOpenRoe& opened) {
                                   if (done) {
                                     done(static_cast<bool>(opened));
                                   }
                                 });
           });
  }

  std::shared_ptr<pp::amp::ChannelSession> BindChannel(const std::string& peer_key, uint32_t channel_id,
                                                       pp::amp::ChannelPolicy policy,
                                                       pp::amp::ChannelSession::FrameHandler on_frame,
                                                       pp::amp::ChannelSession::ClosedCallback on_closed) override {
    return runtime_.WithIoLock([&] {
      return runtime_.BindChannel(peer_key, channel_id, std::move(policy), std::move(on_frame), std::move(on_closed));
    });
  }

  std::shared_ptr<pp::amp::ChannelSession> BindChannelOnLink(
      pp::amp::LinkHandle link, uint32_t channel_id, pp::amp::ChannelPolicy policy,
      pp::amp::ChannelSession::FrameHandler on_frame, pp::amp::ChannelSession::ClosedCallback on_closed) override {
    return runtime_.WithIoLock([&] {
      return runtime_.BindChannel(link, channel_id, std::move(policy), std::move(on_frame), std::move(on_closed));
    });
  }

private:
  Roe<void> RegisterOne(const std::string& peer_key, const std::string& multiaddr, const pp::amp::AddressProof proof) {
    if (auto checked = CheckEndpoint(multiaddr); !checked) {
      return checked;
    }
    NotePending(peer_key, multiaddr);
    OnLane("register an endpoint", [&runtime = runtime_, peer_key, multiaddr, proof] {
      LogIfRefused(runtime.RegisterEndpoint(peer_key, multiaddr, proof), peer_key);
    });
    return {};
  }

  Roe<void> Register(const std::string& peer_key, const std::vector<std::string>& multiaddrs,
                     const pp::amp::AddressProof proof) {
    if (auto checked = CheckEndpoints(multiaddrs); !checked) {
      return checked;
    }
    for (const std::string& ma : multiaddrs) {
      if (CheckEndpoint(ma)) {
        NotePending(peer_key, ma); // the first that parses: the book's preferred
        break;
      }
    }
    OnLane("register endpoints", [&runtime = runtime_, peer_key, multiaddrs, proof] {
      LogIfRefused(runtime.RegisterEndpoints(peer_key, multiaddrs, proof), peer_key);
    });
    return {};
  }

  /**
   * A registration answered and posted, not yet in the book: a read right after it (the send that follows) sees its
   * endpoint, and what it then posts runs after the registration. Kept until a read finds the endpoint itself, or for
   * kPendingFor at most. So an entry can outlive a registration the book refused, or an unregister that landed after
   * it: for up to kPendingFor a read sees an endpoint the book does not hold, and the dial it decides finds none.
   */
  struct PendingEndpoint {
    std::string multiaddr;
    std::chrono::steady_clock::time_point noted;
  };
  static constexpr std::chrono::seconds kPendingFor{2};

  void NotePending(const std::string& peer_key, const std::string& multiaddr) const {
    if (runtime_.OnDriverThread()) {
      return; // registered at once
    }
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(pending_mu_);
    if (pending_.size() >= 256) {
      std::erase_if(pending_, [now](const auto& entry) { return now - entry.second.noted > kPendingFor; });
    }
    pending_[peer_key] = PendingEndpoint{multiaddr, now};
  }

  /** The address of a registration still on its way to the book. */
  std::optional<std::string> PendingMultiaddr(const std::string& peer_key) const {
    std::lock_guard lock(pending_mu_);
    const auto it = pending_.find(peer_key);
    if (it == pending_.end() || std::chrono::steady_clock::now() - it->second.noted > kPendingFor) {
      return std::nullopt;
    }
    return it->second.multiaddr;
  }

  /** `snap` with a registration still on its way to the book. */
  MeshPeerLinkSnapshot WithPending(const std::string& peer_key, MeshPeerLinkSnapshot snap) const {
    std::lock_guard lock(pending_mu_);
    const auto it = pending_.find(peer_key);
    if (it == pending_.end()) {
      return snap;
    }
    if (snap.has_own_endpoint || std::chrono::steady_clock::now() - it->second.noted > kPendingFor) {
      pending_.erase(it); // in the book (or long since); an address booked behind alone is not the registration
      return snap;
    }
    snap.has_endpoint = true;
    snap.has_own_endpoint = true;
    snap.multiaddr = it->second.multiaddr;
    if (snap.phase == MeshPeerLinkPhase::Unavailable) {
      snap.phase = MeshPeerLinkPhase::Idle;
    }
    return snap;
  }

  /** The lane's published view, for a reader off the lane; null on the lane or while nothing is published. */
  std::shared_ptr<const pp::amp::LinkStateView> PublishedView() const {
    if (runtime_.OnDriverThread()) {
      return nullptr;
    }
    auto view = runtime_.LinkState();
    return view->generation > 0 ? view : nullptr;
  }

  /** `fn` on the lane: at once on the driver's thread (it holds the lane), else posted, named for the slow-turn log. */
  void OnLane(const char* name, std::function<void()> fn) const {
    if (runtime_.OnDriverThread()) {
      runtime_.WithIoLock(fn);
      return;
    }
    runtime_.PostToIo(pp::amp::Named(name, std::move(fn)));
  }

  /**
   * A posted registration the check let through can still be refused on the lane: Amp's dial book is full and every
   * key in it is held (a connected link, a dial under way), or the check and the book disagree. The caller was answered
   * already: say so.
   */
  static void LogIfRefused(const Roe<void>& registered, const std::string& peer_key) {
    if (!registered) {
      MeshPortsLog().warning << "amp endpoint registration refused on the lane peer_key=" << LogKey(peer_key) << ": "
                             << registered.error().message;
    }
  }

  pp::amp::AmpRuntime& runtime_;
  mutable std::mutex pending_mu_;
  mutable std::unordered_map<std::string, PendingEndpoint> pending_;
};

std::unique_ptr<IChatPeerLinks> NewAmpChatPeerLinks(pp::amp::AmpRuntime& runtime) {
  return std::make_unique<AmpChatPeerLinks>(runtime);
}

} // namespace pp::mesh
