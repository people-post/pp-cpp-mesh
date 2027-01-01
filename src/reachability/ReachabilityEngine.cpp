#include "mesh/reachability/ReachabilityEngine.h"

#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/PeerId.h"
#include "mesh/reachability/dial_back/client/DialBackClient.h"
#include "mesh/reachability/NatTraversal.h"
#if defined(PP_MESH_ROUTER_MAPPING)
#include "mesh/reachability/RouterPortMapper.h"
#endif
#include "mesh/reachability/NetIfSnapshot.h"
#include "mesh/reachability/ReachabilityNetIf.h"
#include "mesh/shared/AmpUntilSettled.h"
#include "common/ValueJson.h"

// LinkEvent::unasked (IsUnaskedOutsideLink) is Amp v9.12.0's: a consumer pinning an older Amp stops here, not at a
// missing member.
#if !__has_include("amp/AmpVersion.h")
#error "pp-cpp-mesh v14.6 needs pp-cpp-amp >= v9.12.0 (LinkEvent::unasked); move the pp-cpp-amp pin with it"
#else
#include "amp/AmpVersion.h"
#if PP_AMP_VERSION < 9012000
#error "pp-cpp-mesh v14.6 needs pp-cpp-amp >= v9.12.0 (LinkEvent::unasked); move the pp-cpp-amp pin with it"
#endif
#endif

#include <algorithm>
#include <cassert>
#include <chrono>
#include <memory>
#include <optional>
#include <thread>
namespace pp::mesh {

namespace {

using Clock = std::chrono::steady_clock;

ReachabilitySignals AnalyzeAmpListen(const std::string& amp_listen, const std::vector<std::string>& ipv6_addrs) {
  ReachabilitySignals signals;
  if (auto parsed = pp::amp::ParseAdpMultiaddr(amp_listen)) {
    const std::string ip = IpHostFromMultiaddrPrefix(amp_listen);
    signals.listen_is_wildcard = (ip == "0.0.0.0" || ip == "::");
    if (!ip.empty() && !signals.listen_is_wildcard) {
      if (amp_listen.rfind("/ip6/", 0) == 0) {
        signals.has_global_ipv6 = IsGlobalIpv6(ip);
      } else {
        signals.has_private_listen_ip = IsPrivateIpv4(ip);
        signals.has_public_listen_ip = IsPublicIpv4(ip);
      }
    }
  } else {
    signals.listen_is_wildcard =
        amp_listen.find("/ip4/0.0.0.0/") != std::string::npos || amp_listen.find("/ip6/::/") != std::string::npos;
  }
  for (const std::string& addr : ipv6_addrs) {
    if (IsGlobalIpv6(addr)) {
      signals.has_global_ipv6 = true;
      break;
    }
  }
  return signals;
}

std::optional<std::string> FirstAdpBootstrap(const std::vector<std::string>& bootstrap_peers) {
  for (const std::string& ma : bootstrap_peers) {
    if (pp::amp::ParseAdpMultiaddr(ma)) {
      return ma;
    }
  }
  return std::nullopt;
}

void ApplyDialBackResult(ReachabilitySnapshot& result, DialBackClient::ProbeRoe& probed) {
  if (probed) {
    result.signals.dial_back_ok = probed->ok;
    result.signals.dial_back_dialed = probed->dialed;
    result.signals.dial_back_observed = probed->observed;
    if (!probed->ok) {
      result.signals.dial_back_error = probed->error;
    } else {
      const std::string host = IpHostFromMultiaddrPrefix(probed->dialed);
      if (probed->dialed.rfind("/ip6/", 0) == 0 && IsGlobalIpv6(host)) {
        result.signals.has_global_ipv6 = true;
      }
    }
    // Seed-observed reflexive counts as a public IPv4 listen signal for chrome.
    if (!probed->observed.empty()) {
      const std::string oh = IpHostFromMultiaddrPrefix(probed->observed);
      if (probed->observed.rfind("/ip4/", 0) == 0 && IsPublicIpv4(oh)) {
        result.signals.has_public_listen_ip = true;
      }
      if (probed->observed.rfind("/ip6/", 0) == 0 && IsGlobalIpv6(oh)) {
        result.signals.has_global_ipv6 = true;
      }
    }
  } else {
    result.signals.dial_back_error = probed.error().message;
  }
}

constexpr auto kClimbEvery = std::chrono::minutes(30);

} // namespace

struct ReachabilityEngine::Mapping {
  std::mutex mu;
#if defined(PP_MESH_ROUTER_MAPPING)
  RouterPortMapper mapper;
#endif
};

ReachabilityEngine::ReachabilityEngine() : mapping_(std::make_shared<Mapping>()) {}

void ReachabilityEngine::ReleaseRouterMapping() {
  std::lock_guard lock(mapping_->mu);
#if defined(PP_MESH_ROUTER_MAPPING)
  mapping_->mapper.Release();
#endif
}

std::chrono::seconds ReachabilityEngine::NextClimbIn() const {
  const uint32_t lifetime_s = Snapshot().signals.mapping.lifetime_s;
  std::chrono::seconds next = kClimbEvery;
  if (lifetime_s > 0) {
    next = std::min(next, std::chrono::seconds(std::max<uint32_t>(lifetime_s / 2, 60)));
  }
  return next;
}

ReachabilitySnapshot ReachabilityEngine::Snapshot() const {
  std::lock_guard lock(mutex_);
  return snapshot_;
}

void ReachabilityEngine::SetOnUpdated(std::function<void()> callback) {
  std::lock_guard lock(mutex_);
  on_updated_ = std::move(callback);
}

void ReachabilityEngine::Publish(ReachabilitySnapshot snapshot) {
  std::function<void()> callback;
  {
    std::lock_guard lock(mutex_);
    if (snapshot.status != ReachabilityStatus::Checking) {
      climbed_ = snapshot.verdict; // a climb under way keeps the last one's verdict: the relays stay named meanwhile
    } else {
      snapshot.unverified_mapping = snapshot_.unverified_mapping; // and the last hint
    }
    snapshot.verdict = WithRelayedRung(climbed_, park_);
    snapshot_ = std::move(snapshot);
    callback = on_updated_;
  }
  if (callback) {
    callback();
  }
}

void ReachabilityEngine::SetRelayPark(RelayParkSignals park) {
  std::function<void()> callback;
  {
    std::lock_guard lock(mutex_);
    if (park == park_) {
      return;
    }
    park_ = std::move(park);
    ReachVerdict verdict = WithRelayedRung(climbed_, park_);
    if (verdict.path == snapshot_.verdict.path && verdict.relays == snapshot_.verdict.relays &&
        verdict.reason == snapshot_.verdict.reason) {
      return;
    }
    snapshot_.verdict = std::move(verdict);
    callback = on_updated_;
  }
  if (callback) {
    callback();
  }
}

ReachabilityEngine::~ReachabilityEngine() {
  self_.InvalidateAndWait();
}

void ReachabilityEngine::PostStep(std::function<void()> step) {
  std::shared_ptr<pp::SerialExecutor> lane;
  {
    std::lock_guard lock(mutex_);
    lane = lane_;
  }
  auto bound = self_.Bind(std::move(step));
  if (lane) {
    lane->Post(std::move(bound));
  } else {
    bound();
  }
}

bool ReachabilityEngine::OnLane() const {
  std::lock_guard lock(mutex_);
  return !lane_ || lane_->RunsTasksOnCurrentThread();
}

void ReachabilityEngine::StartProbe(AmpReachabilityProbeDeps deps) {
  if (probing_.exchange(true)) {
    return;
  }
  bool hear = false;
  {
    std::lock_guard lock(mutex_);
    lane_ = deps.lane;
    last_deps_ = deps;
    hear = deps.links && heard_links_ != deps.links;
    if (hear) {
      heard_links_ = deps.links;
    }
  }
  if (hear) {
    // Bound: the listener lives as long as the runtime; once this engine is gone it does nothing.
    (void)deps.links->AddLinkEventListener(self_.Bind([this](const pp::amp::LinkEvent& event) {
      if (IsUnaskedOutsideLink(event)) {
        NoteUnaskedInbound();
      }
    }));
  }
  ReachabilitySnapshot checking;
  checking.status = ReachabilityStatus::Checking;
  PostStep([this, checking, deps = std::move(deps)]() mutable {
    Publish(checking);
    RunProbe(std::move(deps));
  });
}

bool ReachabilityEngine::IsUnaskedOutsideLink(const pp::amp::LinkEvent& event) {
  if (event.kind != pp::amp::LinkEvent::Kind::Connected || event.outbound || !event.unasked ||
      event.transport != pp::amp::TransportClass::Adp || event.path_kind != pp::amp::LinkPathKind::Direct ||
      !event.remote) {
    return false;
  }
  const auto formatted = pp::amp::FormatAdpMultiaddr(*event.remote, "x");
  if (!formatted) {
    return false;
  }
  const std::string host = IpHostFromMultiaddrPrefix(*formatted);
  // From the internet: not the home network, and not a carrier's shared space (a neighbour behind the same carrier NAT).
  return event.remote->family == pp::adp::IpEndpoint::Family::V4 ? IsPublicIpv4(host) && !IsCarrierNatIpv4(host)
                                                                 : IsGlobalIpv6(host);
}

void ReachabilityEngine::NoteUnaskedInbound() {
  PostStep([this]() {
    seen_at_ms_ = ReachWallMsNow();
    seen_at_ = Clock::now();
    std::optional<AmpReachabilityProbeDeps> deps;
    ReachPath path = ReachPath::Unknown;
    {
      std::lock_guard lock(mutex_);
      deps = last_deps_;
      path = snapshot_.verdict.path;
    }
    if (deps && path != ReachPath::Direct && path != ReachPath::Mapped) {
      StartProbe(std::move(*deps)); // asks no helper: the evidence is fresh
    }
  });
}

bool ReachabilityEngine::SeenFresh() const {
  return seen_at_ms_ > 0 && Clock::now() - seen_at_ < kSeenFresh;
}

void ReachabilityEngine::RunProbeBlocking(AmpReachabilityProbeDeps deps) {
  StartProbe(std::move(deps));
  while (probing_.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50)); // the host's driver runs the lane
  }
}

void ReachabilityEngine::Complete(ReachabilitySnapshot result, const bool classify) {
  PostStep([this, result = std::move(result), classify]() mutable {
    if (classify) {
      result.status = ClassifyReachability(result.signals);
      result.verdict = ClassifyReachVerdict(result.signals);
      result.verdict.basis = ReachBasis::Probed;
      if (result.verdict.path == ReachPath::Direct || result.verdict.path == ReachPath::Mapped) {
        evidence_at_ms_ = ReachWallMsNow(); // a dial-back from outside passed: evidence for this address
        evidence_address_ = result.verdict.address;
        result.verdict.evidence_at_ms = evidence_at_ms_;
      }
    }
    Publish(std::move(result));
    probing_.store(false);
  });
}

void ReachabilityEngine::RunProbe(AmpReachabilityProbeDeps deps) {
  assert(OnLane());
  ReachabilitySnapshot result;
  result.measured_at = Clock::now();

  if (!deps.links || !deps.dial_back || deps.amp_listen_multiaddr.empty() || deps.local_peer_id.empty()) {
    result.status = ReachabilityStatus::Unknown;
    Complete(std::move(result), /*classify=*/false);
    return;
  }

  result.signals =
      AnalyzeAmpListen(deps.amp_listen_multiaddr, reachability_netif::NetIfSnapshot::Current()->global_ipv6);

  if (SeenFresh()) {
    ClimbWithoutHelper(std::move(deps), std::move(result)); // an outsider got in unasked: no helper to ask
    return;
  }
  ProbeSeed(std::move(deps), std::move(result), Round::Direct);
}

void ReachabilityEngine::AfterRound(AmpReachabilityProbeDeps deps, ReachabilitySnapshot result, const Round round) {
  assert(OnLane());
  // A dial-back the host's own NAT or firewall let in proves nothing (DialBackProvesReach).
  bool public_ipv4 = IsPublicIpv4(IpHostFromMultiaddrPrefix(deps.amp_listen_multiaddr));
  const auto netif = reachability_netif::NetIfSnapshot::Current(); // held: the loop reads into it
  for (const std::string& ip : netif->public_ipv4) {               // every IPv4 address: filter
    public_ipv4 = public_ipv4 || (IsPublicIpv4(ip) && ip.rfind("127.", 0) != 0);
  }
  ReachabilitySignals& signals = result.signals;
  if (round == Round::Mapped) {
    // A pinhole granted and reached counts: it has no other port to test by.
    const bool pinhole = !signals.mapping.pinhole_ip.empty() &&
                         IpHostFromMultiaddrPrefix(signals.dial_back_dialed) == signals.mapping.pinhole_ip;
    if (signals.dial_back_ok && !pinhole && !DialBackProvesReach(signals, public_ipv4, deps.advertised_multiaddrs)) {
      signals.dial_back_ok = false;
      signals.dial_back_error = "the router mapped the port the NAT already gives the seed: a dial-back cannot test it";
    }
    signals.dial_back_via_mapping = signals.dial_back_ok;
    Complete(std::move(result), /*classify=*/true);
    return;
  }
  if (signals.dial_back_ok && !DialBackProvesReach(signals, public_ipv4, deps.advertised_multiaddrs)) {
    signals.dial_back_ok = false;
    signals.dial_back_unproven = true;
    signals.dial_back_error = "dialed back through this host's own NAT state for the seed: not reach";
  }
  const bool mapping_on = deps.router_mapping || deps.try_upnp_first;
#if !defined(PP_MESH_ROUTER_MAPPING)
  if (!deps.map_router) {
    Complete(std::move(result), /*classify=*/true); // this build has no router protocols (HR006)
    return;
  }
#endif
  if (!result.signals.seed_dial_ok || result.signals.dial_back_ok || !mapping_on ||
      ShouldSkipUpnpForListen(deps.amp_listen_multiaddr) || !UdpPortFromMultiaddr(deps.amp_listen_multiaddr)) {
    Complete(std::move(result), /*classify=*/true);
    return;
  }
  ClimbMapped(std::move(deps), std::move(result));
}

void ReachabilityEngine::ClimbWithoutHelper(AmpReachabilityProbeDeps deps, ReachabilitySnapshot result) {
  assert(OnLane());
  bool can_map = (deps.router_mapping || deps.try_upnp_first) && !ShouldSkipUpnpForListen(deps.amp_listen_multiaddr) &&
                 UdpPortFromMultiaddr(deps.amp_listen_multiaddr).has_value();
#if !defined(PP_MESH_ROUTER_MAPPING)
  can_map = can_map && static_cast<bool>(deps.map_router); // this build has no router protocols (HR006)
#endif
  if (can_map) {
    ClimbMapped(std::move(deps), std::move(result), /*probe_after=*/false);
    return;
  }
  FinishWithoutHelper(deps, std::move(result));
}

namespace {

bool SameHostPort(const std::string& a, const std::string& b) {
  return IpHostFromMultiaddrPrefix(a) == IpHostFromMultiaddrPrefix(b) &&
         UdpPortFromMultiaddr(a) == UdpPortFromMultiaddr(b);
}

} // namespace

void ReachabilityEngine::FinishWithoutHelper(const AmpReachabilityProbeDeps& deps, ReachabilitySnapshot result) {
  assert(OnLane());
  const std::vector<std::string> configured = ConfiguredPublicAddresses(deps.advertised_multiaddrs, deps.local_peer_id);
  ReachVerdict& verdict = result.verdict;
  verdict = ReachVerdict{};
  if (SeenFresh()) {
    // An outsider got in unasked: direct, whatever address it came to (a configured one names it).
    verdict.path = ReachPath::Direct;
    verdict.basis = ReachBasis::Seen;
    verdict.address = configured.empty() ? std::string() : configured.front();
    verdict.evidence_at_ms = seen_at_ms_;
    result.status = ReachabilityStatus::Reachable;
  } else if (!configured.empty()) {
    // The operator's word (HR008), with the last evidence from outside for that address beside it, if any.
    verdict.path = ReachPath::Direct;
    verdict.basis = ReachBasis::Configured;
    verdict.address = configured.front();
    const bool proved_here = evidence_address_.empty() || std::ranges::any_of(configured, [this](const auto& ma) {
                               return SameHostPort(ma, evidence_address_);
                             });
    verdict.evidence_at_ms = std::max(proved_here ? evidence_at_ms_ : int64_t{0}, seen_at_ms_);
    result.status = ReachabilityStatus::Reachable;
  } else {
    verdict.reason = ReachReason::NoInboundSeen;
    result.status = ReachabilityStatus::Unknown;
  }
  // A mapping nobody verified: a hint for the host to hand out, never the verdict's or an advertised address (HR002).
  if (const auto mapped = BuildMappedProbeTargets(result.signals.mapping, deps.local_peer_id); !mapped.empty()) {
    result.unverified_mapping = mapped.front();
  }
  Complete(std::move(result), /*classify=*/false);
}

void ReachabilityEngine::ClimbMapped(AmpReachabilityProbeDeps deps, ReachabilitySnapshot result,
                                     const bool probe_after) {
  // The router's answer blocks on sockets (seconds): a `blocking` step, then back onto the lane. The step holds
  // the mapping (not `this`) and the continuation, a no-op once the engine is gone.
  std::function<void(AmpReachabilityProbeDeps, ReachabilitySnapshot)> next;
  if (probe_after) {
    next = self_.Bind([this](AmpReachabilityProbeDeps probe_deps, ReachabilitySnapshot probe_result) {
      ProbeSeed(std::move(probe_deps), std::move(probe_result), Round::Mapped);
    });
  } else {
    next = self_.Bind([this](AmpReachabilityProbeDeps probe_deps, ReachabilitySnapshot probe_result) {
      FinishWithoutHelper(probe_deps, std::move(probe_result));
    });
  }
  const auto port = static_cast<uint16_t>(*UdpPortFromMultiaddr(deps.amp_listen_multiaddr));
  std::string global_ipv6;
  if (const auto v6 = reachability_netif::NetIfSnapshot::Current()->global_ipv6; !v6.empty()) {
    global_ipv6 = v6.front();
  }
  // The external port of the host's conversation with the seed: a mapping there could not be tested.
  uint16_t avoid_port = 0;
  if (const auto observed = UdpPortFromMultiaddr(result.signals.dial_back_observed); observed && *observed > 0) {
    avoid_port = static_cast<uint16_t>(*observed);
  }
  auto map = [next, mapping = mapping_, port, global_ipv6, avoid_port, deps, result]() mutable {
    RouterMappingSignals signals;
    {
      std::lock_guard lock(mapping->mu);
      if (deps.map_router) {
        signals = deps.map_router(port, global_ipv6, deps.mapping_lifetime_s, avoid_port);
      } else {
#if defined(PP_MESH_ROUTER_MAPPING)
        RouterMapRequest request;
        request.internal_port = port;
        request.global_ipv6 = global_ipv6;
        request.lifetime_s = deps.mapping_lifetime_s;
        request.avoid_external_port = avoid_port;
        signals = mapping->mapper.Map(request);
#endif
      }
    }
    result.signals.mapping = signals;
    if (signals.protocol == RouterMappingProtocol::Upnp && signals.external_port > 0) {
      result.signals.upnp_mapped = true; // the old fields, for a UPnP mapping
      result.signals.upnp_external_ip = signals.external_ip;
      result.signals.upnp_external_port = signals.external_port;
    }
    auto lane = deps.lane;
    auto step = [next, deps = std::move(deps), result = std::move(result)]() mutable {
      next(std::move(deps), std::move(result));
    };
    if (lane) {
      lane->Post(std::move(step));
    } else {
      step();
    }
  };
  if (deps.post_worker) {
    auto post_worker = deps.post_worker;
    post_worker(std::move(map));
  } else {
    map();
  }
}

void ReachabilityEngine::ProbeSeed(AmpReachabilityProbeDeps deps, ReachabilitySnapshot result, const Round round) {
  assert(OnLane());
  auto seed_ma = FirstAdpBootstrap(deps.bootstrap_peers);
  if (!seed_ma) {
    result.signals.seed_dial_error = "no ADP bootstrap peers (dial-back needs /udp/…/adp/<wire>/p2p/…)";
    // No helper to probe from: never Blocked (nobody checked); map anyway, and judge by what is configured.
    ClimbWithoutHelper(std::move(deps), std::move(result));
    return;
  }

  // Dial the seed under its PeerId, like everyone else does: a second key for the same peer is a
  // second link, and the two drop each other (the other key's first exchanges fail).
  const std::string seed_peer_id = pp::amp::PeerIdFromMultiaddr(*seed_ma);
  const std::string seed_key = seed_peer_id.empty() ? std::string("reachability:seed") : seed_peer_id;
  if (!deps.links->GetLinkSnapshot(seed_key).has_own_endpoint) {
    if (auto registered = deps.links->RegisterEndpoint(seed_key, *seed_ma); !registered) {
      result.signals.seed_dial_error = registered.error().message;
      Complete(std::move(result), /*classify=*/true);
      return;
    }
  }

  // Link work completes on Amp IO; the result is completed on the lane (Complete).
  auto probe_finished = std::make_shared<std::atomic<bool>>(false);
  // Bound: a link completion arriving after the engine is gone touches nothing.
  auto finish_once = self_.Bind([this, probe_finished, deps, round](ReachabilitySnapshot snap) {
    if (probe_finished->exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    PostStep([this, deps, round, snap = std::move(snap)]() mutable { AfterRound(deps, std::move(snap), round); });
  });

  // Settles when seed dial callback runs or seed dial times out (not when ProbeAsync ends).
  auto seed_settled = std::make_shared<std::atomic<bool>>(false);
  const auto seed_deadline = Clock::now() + std::chrono::milliseconds(10000);
  deps.links->EnsureAssociation(seed_key, [deps, result, seed_key, seed_settled, finish_once,
                                           round](pp::amp::LinkRoe dial_result) mutable {
    if (seed_settled->exchange(true, std::memory_order_acq_rel)) {
      return; // seed dial already timed out
    }
    if (!dial_result) {
      result.signals.seed_dial_ok = false;
      result.signals.seed_dial_error = dial_result.error().message;
      finish_once(std::move(result));
      return;
    }
    result.signals.seed_dial_ok = true;

    if (!deps.dial_back->IsStarted()) {
      result.signals.dial_back_error = "dial-back service not started";
      finish_once(std::move(result));
      return;
    }

    // Direct: the host's own addresses only, so a mapped address is never taken for direct reach. Mapped: the
    // mapping's addresses (HR002: verified before advertised).
    const auto targets = round == Round::Direct
                             ? BuildAmpReachabilityProbeTargets(deps.amp_listen_multiaddr, deps.local_peer_id, {},
                                                                deps.advertised_multiaddrs)
                             : BuildMappedProbeTargets(result.signals.mapping, deps.local_peer_id);
    if (targets.empty()) {
      result.signals.dial_back_ok = false;
      result.signals.dial_back_error = "no public address to dial back";
      finish_once(std::move(result));
      return;
    }
    auto first_targets = targets;
    deps.dial_back->ProbeAsync(
        seed_key, targets,
        [deps, seed_key, first_targets = std::move(first_targets), result = std::move(result), finish_once,
         round](DialBackClient::ProbeRoe probed) mutable {
          // One retry per direct round: the seed's observed host is what it will agree to dial back, which
          // covers NAT hosts with no advertised address.
          if (round == Round::Direct && probed && !probed->ok) {
            const std::string retry =
                BuildObservedHostProbeTarget(probed->observed, deps.amp_listen_multiaddr, deps.local_peer_id);
            if (!retry.empty() && std::find(first_targets.begin(), first_targets.end(), retry) == first_targets.end()) {
              deps.dial_back->ProbeAsync(
                  seed_key, {retry},
                  [result = std::move(result), finish_once](DialBackClient::ProbeRoe retried) mutable {
                    ApplyDialBackResult(result, retried);
                    finish_once(std::move(result));
                  },
                  8000);
              return;
            }
          }
          ApplyDialBackResult(result, probed);
          finish_once(std::move(result));
        },
        8000);
  });

  // An Amp-clock timer (PostAfter) on the seed dial — never a parked thread.
  AmpScheduleUntilSettled(
      deps.post_io, seed_settled, seed_deadline,
      [result, seed_settled, finish_once]() mutable {
        if (seed_settled->exchange(true, std::memory_order_acq_rel)) {
          return;
        }
        result.signals.seed_dial_error = "seed dial timed out";
        finish_once(std::move(result));
      },
      deps.post_after);
}

std::string ReachabilityEngine::FormatOpsStatusJson() const {
  const ReachabilitySnapshot snap = Snapshot();
  common::Object j;
  j.set("status", ReachabilityStatusKey(snap.status));
  j.set("path", ReachPathKey(snap.verdict.path));
  if (snap.verdict.reason != ReachReason::None) {
    j.set("reason", ReachReasonKey(snap.verdict.reason));
  }
  if (!snap.verdict.address.empty()) {
    j.set("address", snap.verdict.address);
  }
  j.set("basis", ReachBasisKey(snap.verdict.basis));
  j.set("evidence_at_ms", snap.verdict.evidence_at_ms);
  if (!snap.unverified_mapping.empty()) {
    j.set("unverified_mapping", snap.unverified_mapping);
  }
  if (!snap.verdict.relays.empty()) {
    std::vector<common::Value> relays(snap.verdict.relays.begin(), snap.verdict.relays.end());
    j.set("relays", common::makeArray(std::move(relays)));
  }
  if (snap.signals.mapping.protocol != RouterMappingProtocol::None) {
    j.set("mapping", RouterMappingProtocolKey(snap.signals.mapping.protocol));
  }
  if (!snap.signals.mapping.error.empty()) {
    j.set("mapping_error", snap.signals.mapping.error);
  }
  j.set("seed_dial_ok", snap.signals.seed_dial_ok);
  j.set("dial_back_ok", snap.signals.dial_back_ok);
  j.set("upnp_mapped", snap.signals.upnp_mapped);
  j.set("has_global_ipv6", snap.signals.has_global_ipv6);
  if (!snap.signals.dial_back_dialed.empty()) {
    j.set("dial_back_dialed", snap.signals.dial_back_dialed);
  }
  if (!snap.signals.dial_back_observed.empty()) {
    j.set("dial_back_observed", snap.signals.dial_back_observed);
  }
  if (!snap.signals.upnp_external_ip.empty()) {
    j.set("upnp_external_ip", snap.signals.upnp_external_ip);
  }
  if (!snap.signals.seed_dial_error.empty()) {
    j.set("seed_dial_error", snap.signals.seed_dial_error);
  }
  if (!snap.signals.dial_back_error.empty()) {
    j.set("dial_back_error", snap.signals.dial_back_error);
  }
  return common::DumpJson(j);
}

} // namespace pp::mesh
