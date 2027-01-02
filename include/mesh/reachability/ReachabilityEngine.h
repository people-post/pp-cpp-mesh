#pragma once

#include "mesh/reachability/Reachability.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/LinkEvents.h"
#include "common/Lifetime.h"
#include "common/SerialExecutor.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {

class DialBackClient;

/** Inputs for an Amp dial-back reachability probe. */
struct AmpReachabilityProbeDeps {
  /** The node's runtime: the seed's address, its dial (was the link manager). */
  pp::amp::AmpRuntime* links = nullptr;
  DialBackClient* dial_back = nullptr;
  std::string amp_listen_multiaddr;
  std::string local_peer_id;
  /** ADP multiaddrs preferred; TCP bootstrap entries are skipped. */
  std::vector<std::string> bootstrap_peers;
  std::function<void(std::function<void()>)> post_worker;
  /** AmpRuntime::PostToIo — prefer ProbeAsync + callbacks over parking a thread. */
  std::function<void(std::function<void()>)> post_io;
  /** AmpRuntime::PostAfter — Amp-clock seed dial deadline. */
  std::function<void(std::chrono::milliseconds, std::function<void()>)> post_after;
  /** The mesh's io lane: where the probe's steps run (null: inline — no Amp, nothing to probe). */
  std::shared_ptr<pp::SerialExecutor> lane;
  /** Old name of `router_mapping` (UPnP was the only protocol); either turns mapping on. Read `router_mapping`. */
  bool try_upnp_first = false;
  /**
   * Climb the mapped rung (projects/home-reach HR001): when the host is not reached at its own address, ask the router
   * for a mapping (PCP, NAT-PMP, UPnP-IGD; an IPv6 pinhole) and dial back to it. Desktop and server builds (HR006).
   */
  bool router_mapping = false;
  /** The mapping lifetime asked of the router (s); the climb renews before half of what it grants. */
  uint32_t mapping_lifetime_s = 7200;
  /**
   * The router mapping to ask instead of the mesh's own (tests); none: PCP, NAT-PMP, then UPnP-IGD. `avoid_port`: the
   * external port of the host's conversation with the seed, which a dial-back cannot test.
   */
  std::function<RouterMappingSignals(uint16_t port, const std::string& global_ipv6, uint32_t lifetime_s,
                                     uint16_t avoid_port)>
      map_router;
  /** Configured public ADP multiaddrs; the seed can only dial back a target on our observed host. */
  std::vector<std::string> advertised_multiaddrs;
};

/**
 * Async reachability probe orchestration (docs/THREADING.md): one climb (projects/home-reach HR001) per probe. It
 * asks a seed to dial back to the host's own addresses (direct); short of that, with `router_mapping`, it maps the
 * port on the router and asks again for the mapped address (mapped, HR002: verified before it is advertised); the
 * verdict says which held and why not (HR003). The probe's steps, its result and `on_updated` run on the mesh's io
 * lane (inline without one); the router mapping (blocking socket waits, a few seconds) is a `blocking` step that hops
 * back. Snapshot reads are thread-safe. Destroy from off the lane: the destructor drops queued steps and waits for one
 * running.
 */
class ReachabilityEngine {
public:
  ReachabilityEngine();
  ~ReachabilityEngine();
  ReachabilityEngine(const ReachabilityEngine&) = delete;
  ReachabilityEngine& operator=(const ReachabilityEngine&) = delete;

  ReachabilitySnapshot Snapshot() const;

  bool IsProbing() const { return probing_.load(); }

  /** Fire-and-forget Amp dial-back probe (steps on the mesh's io lane). */
  void StartProbe(AmpReachabilityProbeDeps deps);

  /** Block until an in-flight probe completes (an operator's status command). */
  void RunProbeBlocking(AmpReachabilityProbeDeps deps);

  /** Ops / operator status JSON line. */
  std::string FormatOpsStatusJson() const;

  /** Subscribe to probe completion. Runs on the mesh's io lane — consumers hop to their own thread. */
  void SetOnUpdated(std::function<void()> callback);

  /**
   * Delete the router mapping and pinhole this engine holds (blocking: up to a few seconds; waits for a mapping step
   * that runs). Off the lane, on stop.
   */
  void ReleaseRouterMapping();

  /**
   * The relayed rung's state (HR004), from whoever keeps this host parked: the verdict becomes Relayed with these
   * relays while the climb found nothing above, and `on_updated` runs when the verdict changes. Any thread.
   */
  void SetRelayPark(RelayParkSignals park);

  /** When the next climb is due (HR001): 30 min, or sooner to renew the mapping before half its lifetime. */
  std::chrono::seconds NextClimbIn() const;

  /**
   * An outsider opened a direct link unasked (v14.6.0, pp-specs node-services NS018): evidence of reach, with no probe.
   * Within kSeenFresh of one, a climb asks no helper — it maps (when the host maps) and says `direct`, basis `seen` —
   * and a host not yet direct or mapped climbs at once. The engine hears its runtime's links itself (StartProbe); a
   * host or a test may tell it too. Any thread.
   */
  void NoteUnaskedInbound();
  /** How long an unasked link stands as evidence: a climb's period. */
  static constexpr std::chrono::minutes kSeenFresh{30};
  /**
   * Whether `event` is such a link: Connected, inbound, unasked (Amp's LinkEvent::unasked: its first datagram came from
   * an endpoint this host's socket had sent nothing to), direct over ADP (not relayed, not punched), from a public
   * address (outside the home network).
   */
  static bool IsUnaskedOutsideLink(const pp::amp::LinkEvent& event);

private:
  struct Mapping;
  enum class Round { Direct, Mapped };

  void RunProbe(AmpReachabilityProbeDeps deps);
  /** Seed dial → dial-back probe for one round's targets. On the lane. */
  void ProbeSeed(AmpReachabilityProbeDeps deps, ReachabilitySnapshot result, Round round);
  /** A round ended: complete, or climb to the mapped rung. On the lane. */
  void AfterRound(AmpReachabilityProbeDeps deps, ReachabilitySnapshot result, Round round);
  /** Map on the router (a blocking step), then the mapped round — or, with no helper to probe from, the end. */
  void ClimbMapped(AmpReachabilityProbeDeps deps, ReachabilitySnapshot result, bool probe_after = true);
  /** No helper to probe from (v14.6.0): map the router if the host maps, then FinishWithoutHelper. On the lane. */
  void ClimbWithoutHelper(AmpReachabilityProbeDeps deps, ReachabilitySnapshot result);
  /** The verdict with no helper: direct by configuration, or unknown; a mapping nobody verified as a hint. */
  void FinishWithoutHelper(const AmpReachabilityProbeDeps& deps, ReachabilitySnapshot result);
  /** Classify, publish, clear `probing_` — on the lane, whatever thread the probe ended on. */
  void Complete(ReachabilitySnapshot result, bool classify);
  /** `step` on the probe's lane, or now without one; dropped once this engine is gone. */
  void PostStep(std::function<void()> step);
  bool OnLane() const;
  void Publish(ReachabilitySnapshot snapshot);

  mutable std::mutex mutex_;
  ReachabilitySnapshot snapshot_;
  /** The climb's own verdict, and the park the relayed rung reads (mutex_): `snapshot_.verdict` is both together. */
  ReachVerdict climbed_;
  /** The last dial-back that passed (ReachVerdict::evidence_at_ms) and the address it proved. On the lane. */
  int64_t evidence_at_ms_ = 0;
  std::string evidence_address_;
  /** The last unasked link from outside (NoteUnaskedInbound): Unix ms, and when by the steady clock. On the lane. */
  int64_t seen_at_ms_ = 0;
  std::chrono::steady_clock::time_point seen_at_{};
  bool SeenFresh() const;
  /** The last climb's inputs, for a climb an unasked link starts; and the runtime whose links it hears. */
  std::optional<AmpReachabilityProbeDeps> last_deps_;
  pp::amp::AmpRuntime* heard_links_ = nullptr;
  RelayParkSignals park_;
  std::function<void()> on_updated_;
  std::atomic<bool> probing_{false};
  /** The running probe's lane (mutex_). */
  std::shared_ptr<pp::SerialExecutor> lane_;
  /** The router mapping (one RouterPortMapper behind a mutex): shared with its blocking step. */
  std::shared_ptr<Mapping> mapping_;
  /**
   * Posted steps: the destructor drops them and waits for one running, and is their end (Lifetime::CloseAndWait): no
   * step bound from then on runs, one that a step running then posts included.
   */
  pp::Lifetime self_;
};

} // namespace pp::mesh
