#include "mesh/reach/AmpCircuitHopReach.h"

#include "mesh/reach/CircuitSameRelayRetry.h"
#include "mesh/host/ChatPeerLinks.h"
#include "mesh/l4/circuit/CircuitRelayTypes.h"
#include "mesh/l4/circuit/CircuitHopAttemptBudget.h"

#include "amp/link/Types.h"
#include "mesh/types/MeshHopDial.h"
#include "mesh/types/RelayNames.h"
#include "mesh/l4/shared/L4ProtocolIds.h"
#include "mesh/shared/AmpUntilSettled.h"
#include "common/SettledWait.h"
#include "common/Logger.h"
#include "common/LogText.h"
#include "mesh/shared/LogKey.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
namespace pp::mesh {
namespace {

/**
 * A relay bridges to a PeerId and a punch is introduced to one: a key that is neither one (an account id, a name) and
 * has no address to read one from leaves them nothing to do. Seen: a card ask's port open keyed by an account id ran
 * four bridges, a punch walk and the signaling fallback before its timeout.
 */
bool NothingToBridgeTo(const IChatPeerLinks& links, const std::string& key) {
  return !IsPeerIdText(key) && !links.GetLinkSnapshot(key).has_endpoint;
}

using Clock = std::chrono::steady_clock;

logging::Logger& AmpReachLog() {
  static logging::Logger log = logging::getLogger("AmpCircuitHopReach");
  return log;
}

using Err = CircuitReachErr;
using Failure = CircuitReachFailure;

Failure Aborted() {
  return Failure::Of(Err::Aborted, "circuit hop aborted");
}

} // namespace

/**
 * One EnsureViaCircuit: the relays it may bridge through, best first, at most kCircuitParallelBridges
 * at once. The first bridge to ack wins: the nested link is established over it alone (no new bridge
 * meanwhile; one more acking then is cancelled), and once it is up every other bridge is cancelled. On
 * the Amp IO strand only.
 */
struct AmpCircuitHopReach::WalkBridge {
  std::string relay;
  CircuitTunnelId id;
  /** Its relay's ack said it forwards a nested link's carriers by tier. */
  bool relay_takes_tiers = false;
  /** Answered, timed out or cancelled: whatever comes later is ignored. */
  std::shared_ptr<std::atomic<bool>> settled = std::make_shared<std::atomic<bool>>(false);
};

struct AmpCircuitHopReach::BridgeWalk {
  std::string target_peer_id;
  CircuitBridgeTarget bridge_target;
  std::vector<std::string> relays;
  std::vector<std::string> advertised;
  std::string sticky;
  int64_t envelope_deadline_ms = 0;
  std::function<bool()> aborted;
  CircuitReachDone on_done;

  /** The next relay in `relays` to bridge through; same-relay retries go before it (`again`) or after them all
   * (`later`): TakeNextCircuitRelay. */
  size_t next = 0;
  std::vector<std::string> again;
  std::vector<std::string> later;
  size_t bridges_started = 0;
  /** The relays given a same-relay retry in this reach (H013's or the sticky one's): one each. */
  std::vector<std::string> retried;
  /** The last relay's miss: what the reach reports when it runs out. */
  Failure last_fail = Failure::Of(Err::RelayUnusable, "circuit hop reach failed");
  /** Bridges started and not answered yet. */
  std::vector<BridgePtr> out;
  /** A bridge acked and the nested link is being established over it. */
  bool nesting = false;
  bool done = false;
};

CircuitReachFailure AmpCircuitHopReach::WrapTunnelFailure(const CircuitClientCoordinator::Failure& tunnel) {
  Err code = Err::Generic;
  switch (tunnel.GetCode()) {
    case CircuitTunnelErr::NotStarted:
      code = Err::Unavailable;
      break;
    case CircuitTunnelErr::BadRequest:
      code = Err::BadRequest;
      break;
    case CircuitTunnelErr::RelayNoEndpoint:
      code = Err::RelayUnusable;
      break;
    case CircuitTunnelErr::RelayLinkFailed:
    case CircuitTunnelErr::ChannelFailed:
    case CircuitTunnelErr::Closed:
    case CircuitTunnelErr::BadReply:
      code = Err::RelayUnreachable;
      break;
    case CircuitTunnelErr::Timeout:
      code = Err::Timeout;
      break;
    case CircuitTunnelErr::Aborted:
      code = Err::Aborted;
      break;
    case CircuitTunnelErr::TargetNotReserved:
      code = Err::TargetNotReserved;
      break;
    case CircuitTunnelErr::TargetUnreachable:
      code = Err::TargetUnreachable;
      break;
    case CircuitTunnelErr::RelayBusy:
    case CircuitTunnelErr::RelayRefused:
    case CircuitTunnelErr::VersionMismatch:
      code = Err::RelayRefused;
      break;
    case CircuitTunnelErr::Ok:
    case CircuitTunnelErr::Generic:
      code = Err::Generic;
      break;
  }
  return Failure::Of(code, detail::AppendFrom("circuit hop reach failed", "tunnel", tunnel.message));
}

CircuitReachFailure AmpCircuitHopReach::WrapPunchFailure(const PunchIntroducerWalk::Failure& punch) {
  const Err code = punch.GetCode() == PunchIntroducerWalk::Err::Unavailable ? Err::Unavailable : Err::PunchFailed;
  return Failure::Of(code, detail::AppendFrom("circuit hop reach: punch failed", "punch", punch.message));
}

AmpCircuitHopReach::AmpCircuitHopReach(CircuitClientCoordinator& circuit, AmpCircuitHopRegistry& hops,
                                       IChatPeerLinks& links, CollectRelays collect_relays, TryPunchAsync try_punch,
                                       TryPunchViaIntroducerAsync try_punch_via_introducer, IoPost post_io,
                                       IoAfter post_after)
    : circuit_(circuit),
      hops_(hops),
      links_(links),
      post_io_(std::move(post_io)),
      post_after_(std::move(post_after)),
      collect_relays_(std::move(collect_relays)),
      try_punch_(std::move(try_punch)),
      try_punch_via_introducer_(std::move(try_punch_via_introducer)) {}

void AmpCircuitHopReach::TryEnsureHopReachableAsync(const std::string& hop_peer_id, CircuitReachDone on_done) {
  if (!on_done) {
    return;
  }
  if (hop_peer_id.empty()) {
    on_done(Failure::Of(Err::BadRequest, "missing hop peer"));
    return;
  }
  auto run = [this, hop_peer_id, on_done = std::move(on_done)]() mutable {
    if (links_.IsConnected(hop_peer_id) || links_.GetLinkSnapshot(hop_peer_id).has_own_endpoint) {
      on_done(CircuitReachRoe());
      return;
    }
    auto after_punch = [this, hop_peer_id,
                        on_done = std::move(on_done)](PunchIntroducerWalk::WalkRoe /*punched*/) mutable {
      if (links_.GetLinkSnapshot(hop_peer_id).has_own_endpoint || links_.IsConnected(hop_peer_id)) {
        on_done(CircuitReachRoe());
        return;
      }
      // A link nested through the circuit, as a 1:1 call's (A024): the hop's control channel and its data lane
      // both ride it, as on a direct link. A tunnel of the media-relay protocol alone carried no lane.
      EnsureViaCircuitAsync(hop_peer_id, std::move(on_done));
    };
    if (try_punch_) {
      try_punch_(hop_peer_id, PeerReachRole::ThirdParty, std::move(after_punch)); // a hop is a third party by role
      return;
    }
    after_punch(PunchIntroducerWalk::Failure::Of(PunchIntroducerWalk::Err::Unavailable, "no punch"));
  };
  if (post_io_) {
    post_io_(std::move(run));
  } else {
    run();
  }
}

void AmpCircuitHopReach::TryEnsurePeerReachableAsync(const std::string& peer_key, CircuitReachDone on_done,
                                                     const bool allow_circuit) {
  TryEnsurePeerReachableViaAsync(peer_key, std::move(on_done), allow_circuit, {});
}

void AmpCircuitHopReach::TryEnsurePeerReachableViaAsync(const std::string& peer_key, CircuitReachDone on_done,
                                                        const bool allow_circuit,
                                                        std::vector<std::string> advertised_relays) {
  TryEnsurePeerReachableWithAsync(peer_key, std::move(on_done), allow_circuit,
                                  CircuitReachHints{std::move(advertised_relays), {}});
}

void AmpCircuitHopReach::TryEnsurePeerReachableWithAsync(const std::string& peer_key, CircuitReachDone on_done,
                                                         const bool allow_circuit, CircuitReachHints hints) {
  if (!on_done) {
    return;
  }
  if (peer_key.empty()) {
    on_done(Failure::Of(Err::BadRequest, "missing peer"));
    return;
  }
  auto run = [this, peer_key, allow_circuit, hints = std::move(hints), on_done = std::move(on_done)]() mutable {
    if (links_.IsConnected(peer_key)) {
      on_done(CircuitReachRoe());
      return;
    }
    if (NothingToBridgeTo(links_, peer_key)) {
      on_done(Failure::Of(Err::BadRequest, "not a PeerId and no address: no relay or punch can reach it"));
      return;
    }
    // has_endpoint alone is not Connected — call-media OpenChannel hangs if we skip dial
    // (dogfooding: via_ok=1 with connected=0). Under dual-NAT, punch sync often registers a
    // *private* advertise MA; EnsureAssociation on that MA burns the dial budget and can drop the
    // hop assoc (hard-w5 Phase-2). Prefer circuit (peer-id-only nested) then punch over direct dial.
    //
    // Dogfood 130521: punch∥circuit on the same ADP UDP path (introducer often = circuit relay)
    // overlapped OpenChannel after EnsureAssociation sendto-miss and AVd ~10s with no tunnel log.
    // Circuit first; punch only if circuit misses. Soft migration can still upgrade later.
    //
    // Answerer reverse-dial (allow_circuit=false): punch only and wait. Circuit StartBridge to the
    // offerer fails with "endpoint not registered" on fleet seeds that do not see the offerer
    // (dogfooding); offerer dials the reserved answerer after inbound grace instead.
    const uint64_t gen = deferred_.Snapshot();
    auto aborted = [tok = deferred_.token(), gen]() { return !pp::Lifetime::Alive(tok, gen); };
    auto settled = std::make_shared<std::atomic<bool>>(false);
    auto finish = [settled, on_done = std::move(on_done)](CircuitReachRoe result) mutable {
      if (settled->exchange(true, std::memory_order_acq_rel)) {
        return;
      }
      if (on_done) {
        on_done(std::move(result));
      }
    };
    auto run_punch = [this, peer_key, role = hints.role, finish, settled,
                      aborted](std::shared_ptr<Failure> last_err) mutable {
      if (aborted()) {
        finish(Aborted());
        return;
      }
      if (!try_punch_) {
        if (links_.IsConnected(peer_key)) {
          finish(CircuitReachRoe());
        } else {
          finish(last_err ? *last_err : Failure::Of(Err::NotConnected, "peer circuit reach failed"));
        }
        return;
      }
      AmpReachLog().info << "TryEnsurePeerReachable punch after circuit miss target=" << LogKey(peer_key);
      try_punch_(peer_key, role,
                 [this, peer_key, finish, settled, last_err, aborted](PunchIntroducerWalk::WalkRoe punched) mutable {
                   if (settled->load(std::memory_order_acquire)) {
                     return;
                   }
                   if (aborted()) {
                     finish(Aborted());
                     return;
                   }
                   if (links_.IsConnected(peer_key)) {
                     finish(CircuitReachRoe());
                     return;
                   }
                   // The circuit's miss says more than the punch's (the punch was the last resort); without
                   // one, the punch's.
                   if (last_err) {
                     finish(*last_err);
                   } else if (!punched) {
                     finish(WrapPunchFailure(punched.error()));
                   } else {
                     finish(Failure::Of(Err::NotConnected, "peer not connected after punch"));
                   }
                 });
    };

    if (!allow_circuit) {
      AmpReachLog().info << "TryEnsurePeerReachable punch-only (no circuit dial) target=" << LogKey(peer_key);
      run_punch(nullptr);
      return;
    }

    EnsureViaCircuitAsync(
        peer_key,
        [this, peer_key, finish, settled, run_punch, aborted](CircuitReachRoe via) mutable {
          if (settled->load(std::memory_order_acquire)) {
            return;
          }
          if (aborted()) {
            finish(Aborted());
            return;
          }
          if (links_.IsConnected(peer_key)) {
            finish(CircuitReachRoe());
            return;
          }
          // Do not fall through to punch after an intentional abort (Leave / ConnectFailed).
          if (!via && via.error().GetCode() == Err::Aborted) {
            finish(via);
            return;
          }
          auto last_err = std::make_shared<Failure>(
              !via ? via.error() : Failure::Of(Err::NotConnected, "peer not connected after circuit"));
          run_punch(std::move(last_err));
        },
        CircuitStandbyPriority::None, std::move(hints));
  };
  if (post_io_) {
    post_io_(std::move(run));
  } else {
    run();
  }
}

void AmpCircuitHopReach::TryEnsureCircuitOnlyAsync(const std::string& peer_key, CircuitReachDone on_done,
                                                   std::vector<std::string> advertised_relays) {
  TryEnsureCircuitOnlyWithAsync(peer_key, std::move(on_done), CircuitReachHints{std::move(advertised_relays), {}});
}

void AmpCircuitHopReach::TryEnsureCircuitOnlyWithAsync(const std::string& peer_key, CircuitReachDone on_done,
                                                       CircuitReachHints hints) {
  if (!on_done) {
    return;
  }
  if (peer_key.empty()) {
    on_done(Failure::Of(Err::BadRequest, "missing peer"));
    return;
  }
  auto run = [this, peer_key, hints = std::move(hints), on_done = std::move(on_done)]() mutable {
    if (links_.IsConnected(peer_key)) {
      on_done(CircuitReachRoe());
      return;
    }
    AmpReachLog().info << "TryEnsureCircuitOnly circuit beside the direct dial target=" << LogKey(peer_key);
    EnsureViaCircuitAsync(
        peer_key,
        [this, peer_key, on_done = std::move(on_done)](CircuitReachRoe via) mutable {
          if (links_.IsConnected(peer_key)) {
            on_done(CircuitReachRoe());
            return;
          }
          on_done(via ? CircuitReachRoe(Failure::Of(Err::NotConnected, "peer not connected after circuit")) : via);
        },
        CircuitStandbyPriority::None, std::move(hints));
  };
  if (post_io_) {
    post_io_(std::move(run));
  } else {
    run();
  }
}

void AmpCircuitHopReach::TryEnsureRelayedAsync(const std::string& peer_key, CircuitReachDone on_done,
                                               const CircuitStandbyPriority standby_priority) {
  if (!on_done) {
    return;
  }
  if (peer_key.empty()) {
    on_done(Failure::Of(Err::BadRequest, "missing peer"));
    return;
  }
  auto run = [this, peer_key, standby_priority, on_done = std::move(on_done)]() mutable {
    if (links_.IsConnectedRelayed(peer_key)) {
      on_done(CircuitReachRoe());
      return;
    }
    AmpReachLog().info << "TryEnsureRelayed circuit (a relayed link beside any direct one) target=" << LogKey(peer_key);
    EnsureViaCircuitAsync(
        peer_key,
        [this, peer_key, on_done = std::move(on_done)](CircuitReachRoe via) mutable {
          if (links_.IsConnectedRelayed(peer_key)) {
            on_done(CircuitReachRoe());
            return;
          }
          on_done(via ? CircuitReachRoe(Failure::Of(Err::NotConnected, "no relayed link after circuit")) : via);
        },
        standby_priority);
  };
  if (post_io_) {
    post_io_(std::move(run));
  } else {
    run();
  }
}

void AmpCircuitHopReach::EnsureViaCircuitAsync(const std::string& target_peer_id, CircuitReachDone on_done,
                                               const CircuitStandbyPriority standby_priority, CircuitReachHints hints) {
  if (!on_done) {
    return;
  }
  // PeerLinkManager is Amp-IO only. A call's connect ticks on its coordinator while MeshPump
  // Ticks on IO — ClearDialBackoff / snapshot / OpenChannel off-strand AVs around dial
  // timeout (dogfooding: ~8s after StartBridge).
  auto run = [this, target_peer_id, standby_priority, hints = std::move(hints),
              on_done = std::move(on_done)]() mutable {
    if (!circuit_.IsStarted()) {
      on_done(Failure::Of(Err::Unavailable, "amp circuit-relay not available"));
      return;
    }
    if (target_peer_id.empty()) {
      on_done(Failure::Of(Err::BadRequest, "amp circuit hop incomplete"));
      return;
    }
    // A nested session exists to give the peer a relay carrier link: only one of those settles it
    // (a direct link beside it does not — relay standby / TX-only escalation want the relay).
    if (links_.IsConnectedRelayed(target_peer_id)) {
      on_done(CircuitReachRoe());
      return;
    }
    if (NothingToBridgeTo(links_, target_peer_id)) {
      on_done(Failure::Of(Err::BadRequest, "not a PeerId and no address: no relay can bridge to it"));
      return;
    }
    if (!collect_relays_) {
      on_done(Failure::Of(Err::NoRelays, "no dialable circuit relays"));
      return;
    }
    auto collected = collect_relays_(target_peer_id);
    // HR005: a relay the target names is tried though it is not on our own surface, when we can dial it (a directory
    // row gave its address): a home node parks where it can, not where each dialer looks.
    for (const std::string& named : hints.advertised_relays) {
      if (named != target_peer_id && std::find(collected.begin(), collected.end(), named) == collected.end() &&
          (links_.IsConnected(named) || links_.GetLinkSnapshot(named).has_endpoint)) {
        collected.push_back(named);
      }
    }
    if (collected.empty()) {
      AmpReachLog().info << "EnsureViaCircuit no dialable circuit relays target=" << logging::LogId(target_peer_id);
      on_done(Failure::Of(Err::NoRelays, "no dialable circuit relays"));
      return;
    }

    std::string sticky;
    if (auto hop = hops_.Find(target_peer_id, pp::amp::kAmpCircuitCarrierProtocolId)) {
      sticky = hop->relay_peer_key;
    } else if (!last_good_relay_peer_key_.empty()) {
      sticky = last_good_relay_peer_key_;
    }
    const int64_t now_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
    auto walk = std::make_shared<BridgeWalk>();
    // H013: the relays the target says it is parked on go first, whatever our own ranking or a recent
    // refusal says; only they earn a same-relay retry on `not registered`.
    walk->advertised = std::move(hints.advertised_relays);
    std::vector<std::string> ordered =
        refusals_.Demote(OrderCircuitRelayAttempts(std::move(collected), sticky,
                                                   [this](const std::string& key) { return links_.IsConnected(key); }),
                         now_ms);
    if (peer_loads_) {
      // Open before busy, full / draining last (a full one refuses at once:
      // cheap, but not first).
      peer_loads_->OrderBest(ordered, MeshService::Relay, PeerLoadBook::NowMs());
    }
    walk->relays = PutAdvertisedRelaysFirst(std::move(ordered), walk->advertised);
    // docs/DHT.md § 8.4, Lower: the DHT helper that found the target goes after the other relays of its band. The
    // last move of the order, and only a move: the helper stays in the walk.
    walk->relays = PutRelayLastInBand(std::move(walk->relays), walk->advertised, hints.last_in_band);
    walk->target_peer_id = target_peer_id;
    walk->sticky = sticky;
    walk->bridge_target.target_peer_id = target_peer_id;
    walk->bridge_target.target_protocol = pp::amp::kAmpCircuitCarrierProtocolId;
    walk->bridge_target.standby_priority = standby_priority;
    // Peer-id-only: punch/sync often registers the peer's *private* advertise MA on the dialer;
    // sending that as target_multiaddr makes the hop overwrite its SNAT-learned book entry and
    // fail dual-NAT (dogfooding, the hard lab).
    walk->envelope_deadline_ms = NowMs() + kCircuitReachEnvelopeMs;
    walk->aborted = [tok = deferred_.token(), gen = deferred_.Snapshot()]() { return !pp::Lifetime::Alive(tok, gen); };
    walk->on_done = std::move(on_done);

    AmpReachLog().info << "EnsureViaCircuit start target=" << logging::LogId(target_peer_id)
                       << " relays=" << walk->relays.size() << " advertised=" << walk->advertised.size()
                       << " sticky=" << sticky << " envelope_ms=" << kCircuitReachEnvelopeMs
                       << " max_bridges=" << kCircuitMaxStartBridgeAttempts << " at_once=" << kCircuitParallelBridges;
    FillBridges(walk);
  };
  if (post_io_) {
    post_io_(std::move(run));
  } else {
    run();
  }
}

int64_t AmpCircuitHopReach::NowMs() const {
  if (now_ms_) {
    return now_ms_();
  }
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

void AmpCircuitHopReach::AfterMs(const int64_t delay_ms, const std::shared_ptr<std::atomic<bool>>& settled,
                                 std::function<void()> on_timeout) {
  AmpScheduleUntilSettled(post_io_, settled, Clock::now() + std::chrono::milliseconds(delay_ms), std::move(on_timeout),
                          post_after_);
}

bool AmpCircuitHopReach::RelayUsable(BridgeWalk& walk, const std::string& relay_key) {
  if (relay_key == walk.target_peer_id) {
    AmpReachLog().info << "EnsureViaCircuit skip self-relay target=" << logging::LogId(walk.target_peer_id);
    walk.last_fail = Failure::Of(Err::RelayUnusable, "circuit hop reach failed: relay is target");
    return false;
  }
  if (!links_.GetLinkSnapshot(relay_key).has_endpoint) {
    AmpReachLog().info << "EnsureViaCircuit skip relay=" << LogKey(relay_key) << " reason=!endpoint";
    walk.last_fail = Failure::Of(Err::RelayUnusable, "circuit hop reach failed: relay !endpoint");
    return false;
  }
  // Defense: capability ingest can leave Preferred as /ip4/0.0.0.0 (dogfooding). Connected
  // relays are peer-id-only safe; otherwise skip undialable Preferred before StartBridge.
  if (!links_.IsConnected(relay_key)) {
    if (auto relay_ma = links_.PreferredMultiaddr(relay_key);
        relay_ma && !CircuitHopMultiaddrIsUdpDialable(*relay_ma)) {
      AmpReachLog().info << "EnsureViaCircuit skip relay=" << LogKey(relay_key)
                         << " reason=undialable_preferred preferred_ma=" << logging::LogAddress(*relay_ma);
      walk.last_fail = Failure::Of(Err::RelayUnusable, "circuit hop reach failed: relay preferred undialable");
      return false;
    }
  }
  return true;
}

void AmpCircuitHopReach::FillBridges(const WalkPtr& walk) {
  if (walk->done) {
    return;
  }
  if (walk->aborted()) {
    AmpReachLog().info << "EnsureViaCircuit aborted target=" << logging::LogId(walk->target_peer_id);
    FinishWalk(walk, Aborted());
    return;
  }
  using Stop = WalkStop;
  Stop stop = Stop::None;
  int64_t remaining_ms = 0;
  while (!walk->nesting && walk->out.size() < kCircuitParallelBridges) {
    if (walk->again.empty() && walk->next >= walk->relays.size() && walk->later.empty()) {
      stop = Stop::Exhausted;
      break;
    }
    if (walk->bridges_started >= kCircuitMaxStartBridgeAttempts) {
      stop = Stop::Cap;
      break;
    }
    remaining_ms = walk->envelope_deadline_ms - NowMs();
    const int64_t bridge_timeout_ms = CircuitStartBridgeTimeoutMs(remaining_ms, /*nested_session=*/true);
    if (bridge_timeout_ms <= 0) {
      stop = Stop::Envelope;
      break;
    }
    const std::optional<CircuitNextRelay> pick =
        TakeNextCircuitRelay(walk->again, walk->relays, walk->next, walk->later);
    if (pick->untried && !RelayUsable(*walk, pick->relay)) {
      continue;
    }
    LaunchBridge(walk, pick->relay, bridge_timeout_ms, remaining_ms);
  }
  if (walk->out.empty() && !walk->nesting && !walk->done) {
    FinishWalkOutOfRelays(walk, stop, remaining_ms);
  }
}

void AmpCircuitHopReach::FinishWalkOutOfRelays(const WalkPtr& walk, const WalkStop stop, const int64_t remaining_ms) {
  using Stop = WalkStop;
  if (stop == Stop::Envelope) {
    AmpReachLog().info << "EnsureViaCircuit envelope exhausted target=" << logging::LogId(walk->target_peer_id)
                       << " remaining_ms=" << remaining_ms << " bridges=" << walk->bridges_started
                       << " last=" << walk->last_fail.message;
    // The envelope ran out: a timeout, unless a relay said something more telling.
    FinishWalk(walk, walk->last_fail.GetCode() == Err::RelayUnusable
                         ? Failure::Of(Err::Timeout, detail::AppendFrom("circuit hop reach: envelope exhausted", "last",
                                                                        walk->last_fail.message))
                         : walk->last_fail);
    return;
  }
  if (stop == Stop::Cap) {
    AmpReachLog().info << "EnsureViaCircuit bridge cap target=" << logging::LogId(walk->target_peer_id)
                       << " bridges=" << walk->bridges_started << " last=" << walk->last_fail.message;
  } else {
    AmpReachLog().info << "EnsureViaCircuit exhausted relays target=" << logging::LogId(walk->target_peer_id)
                       << " tried_bridges=" << walk->bridges_started << " last=" << walk->last_fail.message;
  }
  FinishWalk(walk, walk->last_fail);
}

void AmpCircuitHopReach::LaunchBridge(const WalkPtr& walk, const std::string& relay_key,
                                      const int64_t bridge_timeout_ms, const int64_t remaining_ms) {
  // Dogfood: EnsureAssociation on the call peer can leave relays in DialInBackoff;
  // clear before StartBridge so circuit can dial the hop. Do not AbortInflightDial —
  // that ScheduleDropLink's a Backoff link while FinishDial's drop is still pending;
  // EnsureAssociation then DropLink-sync + redial, and Tick destroys the new dial (131904).
  links_.ClearDialBackoff(relay_key);
  AmpReachLog().info << "EnsureViaCircuit try relay=" << LogKey(relay_key)
                     << " target=" << logging::LogId(walk->target_peer_id) << " bridge_timeout_ms=" << bridge_timeout_ms
                     << " bridges_started=" << walk->bridges_started << " in_flight=" << walk->out.size()
                     << " remaining_ms=" << remaining_ms;
  auto bridge = std::make_shared<WalkBridge>();
  bridge->relay = relay_key;
  ++walk->bridges_started;
  bridge->id = circuit_.StartBridge(
      relay_key, walk->bridge_target, {}, {},
      [this, walk, bridge](CircuitClientCoordinator::BridgeRoe result) {
        OnBridgeFinished(walk, bridge, std::move(result));
      },
      static_cast<int>(bridge_timeout_ms));
  if (!bridge->id) {
    walk->last_fail = Failure::Of(Err::RelayUnusable, "circuit hop reach failed: StartBridge rejected");
    AmpReachLog().info << "EnsureViaCircuit StartBridge reject relay=" << LogKey(relay_key);
    return;
  }
  walk->out.push_back(bridge);
  NoteInflightTunnel(bridge->id);
  // Outer settle slightly past StartBridge so TickDeadlines can finish TearDown first.
  AfterMs(bridge_timeout_ms + 500, bridge->settled, [this, walk, bridge]() { OnBridgeTimeout(walk, bridge); });
}

void AmpCircuitHopReach::ForgetBridge(BridgeWalk& walk, const WalkBridge& bridge) {
  std::erase_if(walk.out, [&bridge](const BridgePtr& b) { return b.get() == &bridge; });
  ClearInflightTunnel(bridge.id);
}

void AmpCircuitHopReach::RefillSoon(const WalkPtr& walk) {
  // After a miss, FinishDial only ScheduleDropLink's. Nested Drive under an active PostToIo
  // drain skips the queue (AmpRuntime::pumping_) but Tick still flushes drops. Then defer
  // the next StartBridge onto PostToIo so BeginOutbound is not stacked on the finish cb.
  if (post_io_) {
    post_io_([this, walk]() { FillBridges(walk); });
  } else {
    FillBridges(walk);
  }
}

void AmpCircuitHopReach::OnBridgeFinished(const WalkPtr& walk, const BridgePtr& bridge,
                                          CircuitClientCoordinator::BridgeRoe result) {
  const std::shared_ptr<pp::amp::ChannelSession> session = result ? result->session : nullptr;
  if (bridge->settled->exchange(true, std::memory_order_acq_rel)) {
    // Cancelled or timed out while its ack was on the way: CancelTunnel no longer reached it.
    ReleaseBridge(bridge->id, session);
    return;
  }
  ForgetBridge(*walk, *bridge);
  if (walk->done) {
    ReleaseBridge(bridge->id, session); // the walk ended meanwhile (another bridge won, or it ran out)
    return;
  }
  if (walk->aborted()) {
    ReleaseBridge(bridge->id, session);
    AmpReachLog().info << "EnsureViaCircuit aborted after tunnel relay=" << LogKey(bridge->relay);
    FinishWalk(walk, Aborted());
    return;
  }
  if (!result || !result->session) {
    OnBridgeMissed(walk, *bridge, result);
    return;
  }
  if (walk->nesting) {
    // Another bridge acked first and the nested link is being established over it: one is enough.
    AmpReachLog().info << "EnsureViaCircuit second bridge acked while nesting relay=" << LogKey(bridge->relay)
                       << " (cancelled)";
    ReleaseBridge(bridge->id, session);
    return;
  }
  bridge->relay_takes_tiers = result->relay_takes_tiers;
  NestOverBridge(walk, bridge, result->session);
}

void AmpCircuitHopReach::OnBridgeMissed(const WalkPtr& walk, const WalkBridge& bridge,
                                        const CircuitClientCoordinator::BridgeRoe& result) {
  const CircuitTunnelErr tunnel_code = !result ? result.error().GetCode() : CircuitTunnelErr::Generic;
  walk->last_fail = !result ? WrapTunnelFailure(result.error())
                            : Failure::Of(Err::RelayUnreachable, "circuit hop reach failed: tunnel no session");
  const std::string relay_ma = links_.PreferredMultiaddr(bridge.relay).value_or("");
  AmpReachLog().info << "EnsureViaCircuit tunnel miss relay=" << LogKey(bridge.relay)
                     << " preferred_ma=" << logging::LogAddress(relay_ma) << " err=" << walk->last_fail.message;
  if (!result && (tunnel_code == CircuitTunnelErr::RelayRefused || tunnel_code == CircuitTunnelErr::VersionMismatch)) {
    // Not ready, not for us, or it needs an update: the next reach tries it after the others.
    refusals_.Note(bridge.relay,
                   std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
  }
  circuit_.CancelTunnel(bridge.id);
  // One retry at a relay per reach (CircuitSameRelayRetry.h): H013's at a relay the target advertised, which a timeout
  // there also takes (a `not registered` answered just before our deadline reads as one on a slow or lossy path), or
  // the sticky one's (H010). A timeout's waits until the relays not yet tried have had their bridge.
  const CircuitSameRelayRetry again = TakeSameRelayRetry(tunnel_code, bridge.relay, walk->advertised, walk->sticky,
                                                         walk->bridges_started, walk->retried);
  if (again.retry) {
    AmpReachLog().info << "EnsureViaCircuit same-relay retry relay=" << LogKey(bridge.relay)
                       << " bridges=" << walk->bridges_started << " announce=" << again.announce
                       << " later=" << again.later;
    // Announced, the target re-parks there (PreferLateReserve) while we retry. After a timeout the retry is not told
    // as chosen: the relay may only hang.
    if (again.announce && on_relay_chosen_) {
      on_relay_chosen_(bridge.relay);
    }
    (again.later ? walk->later : walk->again).push_back(bridge.relay);
  }
  RefillSoon(walk);
}

void AmpCircuitHopReach::OnBridgeTimeout(const WalkPtr& walk, const BridgePtr& bridge) {
  if (bridge->settled->exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  ForgetBridge(*walk, *bridge);
  // Dogfood 997c1c6f / 131904: waiter while OpenChannel live; cancel and
  // flush pending drops before the next relay dial.
  circuit_.CancelTunnel(bridge->id);
  if (walk->done) {
    return;
  }
  if (walk->aborted()) {
    FinishWalk(walk, Aborted());
    return;
  }
  walk->last_fail = Failure::Of(Err::Timeout, "circuit hop reach failed: tunnel timeout");
  AmpReachLog().info << "EnsureViaCircuit tunnel timeout relay=" << LogKey(bridge->relay)
                     << " cancelling tunnel before next relay";
  // Timeouts are not sticky-retry — hop was dialing / hung.
  RefillSoon(walk);
}

void AmpCircuitHopReach::NestOverBridge(const WalkPtr& walk, const BridgePtr& bridge,
                                        const std::shared_ptr<pp::amp::ChannelSession>& session) {
  const int64_t nest_ms = CircuitNestedEstablishTimeoutMs(walk->envelope_deadline_ms - NowMs());
  if (nest_ms <= 0) {
    walk->last_fail = Failure::Of(Err::Timeout, "circuit hop reach failed: nested timeout");
    AmpReachLog().info << "EnsureViaCircuit nested envelope miss relay=" << LogKey(bridge->relay);
    ReleaseBridge(bridge->id, session);
    RefillSoon(walk);
    return;
  }
  // Keep tunnel noted until nested settles so AbortPending can hard-cancel mid-Establish.
  NoteInflightTunnel(bridge->id);
  walk->nesting = true;
  auto nested_settled = std::make_shared<std::atomic<bool>>(false);
  links_.EstablishNestedOverCarrier(walk->target_peer_id, session, true,
                                    [this, walk, bridge, session, nested_settled](IChatPeerLinks::LinkRoe nested) {
                                      if (!nested_settled->exchange(true, std::memory_order_acq_rel)) {
                                        OnNestedDone(walk, *bridge, session, std::move(nested), false);
                                      }
                                    });
  AfterMs(nest_ms, nested_settled, [this, walk, bridge, session, nested_settled]() {
    if (nested_settled->exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    AmpReachLog().info << "EnsureViaCircuit nested timeout relay=" << LogKey(bridge->relay)
                       << " cancelling tunnel before next relay";
    OnNestedDone(walk, *bridge, session, IChatPeerLinks::Failure::Of(IChatPeerLinks::Err::Generic, "nested timeout"),
                 true);
  });
}

void AmpCircuitHopReach::OnNestedDone(const WalkPtr& walk, const WalkBridge& bridge,
                                      const std::shared_ptr<pp::amp::ChannelSession>& session,
                                      IChatPeerLinks::LinkRoe nested, const bool timed_out) {
  ClearInflightTunnel(bridge.id);
  walk->nesting = false;
  if (walk->done || walk->aborted()) {
    ReleaseBridge(bridge.id, session);
    FinishWalk(walk, Aborted());
    return;
  }
  if (!nested) {
    walk->last_fail = timed_out ? Failure::Of(Err::NestedFailed, "circuit hop reach failed: nested timeout")
                                : Failure::Of(Err::NestedFailed, detail::AppendFrom("circuit hop reach failed: nested",
                                                                                    "link", nested.error().message));
    if (!timed_out) {
      AmpReachLog().info << "EnsureViaCircuit nested miss relay=" << LogKey(bridge.relay)
                         << " target=" << logging::LogId(walk->target_peer_id) << " err=" << walk->last_fail.message;
    }
    ReleaseBridge(bridge.id, session);
    RefillSoon(walk);
    return;
  }
  (void)hops_.Install(walk->target_peer_id, bridge.relay, pp::amp::kAmpCircuitCarrierProtocolId, session, bridge.id);
  NoteRelayChosen(bridge.relay);
  AmpReachLog().info << "EnsureViaCircuit nested ok relay=" << LogKey(bridge.relay)
                     << " target=" << logging::LogId(walk->target_peer_id) << " tiers=" << bridge.relay_takes_tiers;
  if (bridge.relay_takes_tiers) {
    AddTierCarriers(walk->target_peer_id, bridge.relay);
  }
  FinishWalk(walk, CircuitReachRoe());
}

void AmpCircuitHopReach::AddTierCarriers(const std::string& target, const std::string& relay) {
  if (links_.NestedPeerTakesCarrierTiers(target) == std::optional<bool>(false)) {
    return; // an older peer (unknown yet: tried — the link holds the carrier until the peer's offer says)
  }
  for (const auto tier : {pp::amp::TrafficTier::Immediate, pp::amp::TrafficTier::Leftover}) {
    CircuitBridgeTarget bridge_target;
    bridge_target.target_peer_id = target;
    bridge_target.target_protocol = pp::amp::kAmpCircuitCarrierProtocolId;
    bridge_target.carrier_tier = static_cast<uint8_t>(tier);
    auto id = std::make_shared<CircuitTunnelId>();
    *id = circuit_.StartBridge(
        relay, bridge_target, {}, {},
        [this, target, tier, id](CircuitClientCoordinator::BridgeRoe result) {
          if (!result || !result->session) {
            AmpReachLog().info << "EnsureViaCircuit tier carrier miss target=" << LogKey(target)
                               << " tier=" << static_cast<int>(tier);
            return; // the tier stays on the first carrier
          }
          links_.AddNestedCarrier(target, tier, result->session); // the link's now; the record goes
          circuit_.CancelTunnel(*id);
        },
        static_cast<int>(kCircuitDefaultBridgeTimeoutMs));
  }
}

void AmpCircuitHopReach::ReleaseBridge(const CircuitTunnelId id,
                                       const std::shared_ptr<pp::amp::ChannelSession>& session) {
  // A bridged tunnel is the client's no more (CancelTunnel only forgets it): its channel to the relay
  // is closed here, which ends the relay's splice — else the relay kept both legs open.
  if (session) {
    session->Close();
  }
  circuit_.CancelTunnel(id);
}

void AmpCircuitHopReach::NoteRelayChosen(const std::string& relay_key) {
  last_good_relay_peer_key_ = relay_key;
  refusals_.Clear(relay_key);
  if (on_relay_chosen_) {
    on_relay_chosen_(relay_key);
  }
}

void AmpCircuitHopReach::FinishWalk(const WalkPtr& walk, CircuitReachRoe result) {
  if (std::exchange(walk->done, true)) {
    return;
  }
  // The bridges still out lost: cancel them (the relay releases its legs; nothing was nested over them).
  for (const auto& bridge : std::exchange(walk->out, {})) {
    bridge->settled->store(true, std::memory_order_release);
    ClearInflightTunnel(bridge->id);
    circuit_.CancelTunnel(bridge->id);
    AmpReachLog().info << "EnsureViaCircuit cancel the other bridge relay=" << LogKey(bridge->relay);
  }
  if (auto done = std::exchange(walk->on_done, nullptr)) { // exchange: a moved-from std::function may keep its target
    done(std::move(result));
  }
}

void AmpCircuitHopReach::NoteInflightTunnel(const CircuitTunnelId id) {
  if (!id) {
    return;
  }
  std::lock_guard lock(inflight_mu_);
  if (std::find(inflight_tunnels_.begin(), inflight_tunnels_.end(), id.value) == inflight_tunnels_.end()) {
    inflight_tunnels_.push_back(id.value);
  }
}

void AmpCircuitHopReach::ClearInflightTunnel(const CircuitTunnelId id) {
  if (!id) {
    return;
  }
  std::lock_guard lock(inflight_mu_);
  std::erase(inflight_tunnels_, id.value);
}

std::vector<CircuitTunnelId> AmpCircuitHopReach::TakeInflightTunnels() {
  std::vector<uint64_t> values;
  {
    std::lock_guard lock(inflight_mu_);
    values.swap(inflight_tunnels_);
  }
  std::vector<CircuitTunnelId> ids;
  ids.reserve(values.size());
  for (const uint64_t value : values) {
    ids.push_back(CircuitTunnelId{value});
  }
  return ids;
}

void AmpCircuitHopReach::AbortPending() {
  deferred_.Invalidate();
  const std::vector<CircuitTunnelId> ids = TakeInflightTunnels();
  for (const CircuitTunnelId id : ids) {
    circuit_.CancelTunnel(id);
  }
  AmpReachLog().info << "AbortPending gen=" << deferred_.Snapshot() << " cancelled_tunnels=" << ids.size();
}

CircuitReachRoe AmpCircuitHopReach::TryEnsureHopReachable(const std::string& hop_peer_id) {
  if (stopping_ && stopping_()) {
    AmpReachLog().debug << "TryEnsureHopReachable rejected: shutting down";
    return Failure::Of(Err::Unavailable, "shutdown in progress");
  }
  SettledWait<void, Failure> wait;
  TryEnsureHopReachableAsync(hop_peer_id, [wait](CircuitReachRoe value) { wait.Finish(std::move(value)); });
  const auto deadline = Clock::now() + std::chrono::milliseconds(30000);
  // Blocks this thread until the answer: the driver runs the lane meanwhile (never the lane's own thread).
  return wait.Wait(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()),
                   Failure::Of(Err::Timeout, "circuit hop reach timed out"));
}

CircuitReachRoe AmpCircuitHopReach::TryEnsurePeerReachable(const std::string& peer_key) {
  if (stopping_ && stopping_()) {
    AmpReachLog().debug << "TryEnsurePeerReachable rejected: shutting down";
    return Failure::Of(Err::Unavailable, "shutdown in progress");
  }
  SettledWait<void, Failure> wait;
  TryEnsurePeerReachableAsync(peer_key, [wait](CircuitReachRoe value) { wait.Finish(std::move(value)); });
  const auto deadline = Clock::now() + std::chrono::milliseconds(30000);
  // Blocks this thread until the answer: the driver runs the lane meanwhile (never the lane's own thread).
  return wait.Wait(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()),
                   Failure::Of(Err::Timeout, "call-media circuit reach timed out"));
}

void AmpCircuitHopReach::TryUpgradeToDirectAsync(const std::string& peer_key, CircuitReachDone on_done) {
  if (!on_done) {
    return;
  }
  if (peer_key.empty()) {
    on_done(Failure::Of(Err::BadRequest, "missing upgrade peer"));
    return;
  }
  if (!try_punch_via_introducer_) {
    on_done(Failure::Of(Err::Unavailable, "circuit upgrade punch unavailable"));
    return;
  }
  // The circuit's relay introduces the punch. The circuit itself is left alone: the call moves
  // onto the direct link make-before-break and releases its relayed path.
  std::vector<std::string> introducers;
  if (std::optional<AmpCircuitHopRegistry::Hop> hop = hops_.Find(peer_key, pp::amp::kAmpCircuitCarrierProtocolId)) {
    introducers.push_back(hop->relay_peer_key);
  } else {
    introducers = ParkedRelaysFor(peer_key);
  }
  if (introducers.empty()) {
    on_done(Failure::Of(Err::NoCircuit, "no circuit hop to upgrade"));
    return;
  }
  UpgradeVia(std::make_shared<const std::vector<std::string>>(std::move(introducers)), 0, peer_key, std::move(on_done));
}

std::vector<std::string> AmpCircuitHopReach::ParkedRelaysFor(const std::string& peer_key) {
  // Only the dialer of a circuit records its hop. The peer reached us through a relay we are parked
  // on, so on the target's side those relays are the candidates: connected, holding our reservation.
  const auto snap = links_.SnapshotByPeerId(peer_key);
  if (snap.base.phase != pp::amp::PeerLinkPhase::Connected || !snap.base.carrier_backed || !collect_relays_) {
    return {};
  }
  std::vector<std::string> parked;
  for (std::string& relay : collect_relays_(peer_key)) {
    if (circuit_.HoldsReservation(relay) && links_.IsConnected(relay)) {
      parked.push_back(std::move(relay));
    }
  }
  return parked;
}

void AmpCircuitHopReach::UpgradeVia(std::shared_ptr<const std::vector<std::string>> introducers, const size_t next,
                                    const std::string& peer_key, CircuitReachDone on_done) {
  const std::string& relay = (*introducers)[next];
  AmpReachLog().info << "upgrade punch via relay=" << LogKey(relay) << " target=" << LogKey(peer_key) << " ("
                     << next + 1 << "/" << introducers->size() << ")";
  try_punch_via_introducer_(
      relay, peer_key,
      [this, introducers, next, peer_key, on_done = std::move(on_done)](PunchIntroducerWalk::WalkRoe punched) mutable {
        if (!punched) {
          // A relay the peer did not come through does not know it: the next one may. A refusal is the peer's.
          if (punched.error().GetCode() != PunchIntroducerWalk::Err::Declined && next + 1 < introducers->size() &&
              !(stopping_ && stopping_())) {
            UpgradeVia(introducers, next + 1, peer_key, std::move(on_done));
            return;
          }
          on_done(WrapPunchFailure(punched.error()));
          return;
        }
        const auto snap = links_.SnapshotByPeerId(peer_key);
        if (snap.base.phase != pp::amp::PeerLinkPhase::Connected || snap.base.carrier_backed) {
          on_done(Failure::Of(Err::NotConnected, "upgrade punch did not yield a direct link"));
          return;
        }
        on_done(CircuitReachRoe());
      });
}

} // namespace pp::mesh
