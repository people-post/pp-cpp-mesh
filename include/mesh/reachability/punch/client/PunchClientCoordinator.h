#pragma once

#include "amp/link/AmpRuntime.h"
#include "mesh/reachability/punch/PunchLinkOps.h"
#include "mesh/reachability/punch/PunchTypes.h"
#include "mesh/shared/PeerReachRole.h"
#include "mesh/types/AddressDisclosure.h"
#include "common/CodedFailure.h"
#include "common/Error.h"
#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace pp::mesh {

/**
 * Client (initiator) side of Amp coordinated punch (`kAmpPunchProtocolId`, H009 / L3.25a–d): ask an
 * introducer to punch us through to a target (cold, or upgrade over a circuit relay), then burst on
 * its `sync`; or burst candidates exchanged over call signaling (H012).
 *
 * Prefer the *Async calls. Sync forms block their thread until the answer while the host's driver runs the lane: never on the lane, never on a
 * manually driven harness (its tests take the *Async form and pump).
 */
class PunchClientCoordinator {
public:
  using Err = PunchErr;
  using Failure = PunchFailure;
  using PunchRoe = CodedRoe<PunchResult, Err>;
  explicit PunchClientCoordinator(pp::amp::AmpRuntime& runtime);

  PunchClientCoordinator(const PunchClientCoordinator&) = delete;
  PunchClientCoordinator& operator=(const PunchClientCoordinator&) = delete;

  void Start() { stopped_.store(false, std::memory_order_release); }
  void Stop() { stopped_.store(true, std::memory_order_release); }
  bool IsStarted() const { return !stopped_.load(std::memory_order_acquire); }
  /**
   * The host's direct-connections audience: a punch toward a target outside it (by its PeerId: the target, or the
   * peer a signaling burst's addresses name) is refused as OutsideAudience before anything is sent. None: every
   * target. A cold punch toward a PeerReachRole::ThirdParty target is not held by it.
   */
  void SetAddressDisclosure(const AddressDisclosureGate* gate) { disclosure_.store(gate, std::memory_order_release); }

  /** `role`: whom the target is (PeerReachRole); a Peer outside the audience is refused, a ThirdParty is not. */
  void TryColdPunchAsync(const std::string& introducer_peer_key, const std::string& target_peer_id,
                         const std::vector<std::string>& my_addrs, std::function<void(PunchRoe)> on_done,
                         int window_ms = 2000, PeerReachRole role = PeerReachRole::Peer);

  /** A direct upgrade of a peer's relayed link: the target is a Peer, held by the audience. */
  void TryUpgradePunchAsync(const std::string& introducer_peer_key, const std::string& target_peer_id,
                            const std::vector<std::string>& my_addrs, std::function<void(PunchRoe)> on_done,
                            int window_ms = 2000);

  /**
   * H012 / L3.25d: burst-dial peer candidates without an Amp introducer Session.
   * Caller exchanged addrs + window over call-control (`call_punch_*`).
   * `on_done` runs once, on the lane or before this returns; a call that Stop overtakes may drop it uncalled.
   */
  void TrySignalingPunchBurstAsync(const std::vector<std::string>& peer_addrs, std::function<void(PunchRoe)> on_done,
                                   int window_ms = 2000);

  PunchRoe TryColdPunch(const std::string& introducer_peer_key, const std::string& target_peer_id,
                        const std::vector<std::string>& my_addrs, int window_ms = 2000);

  /** L3.25c: same wire as cold punch with reason=upgrade (R1 / circuit relay as introducer). */
  PunchRoe TryUpgradePunch(const std::string& introducer_peer_key, const std::string& target_peer_id,
                           const std::vector<std::string>& my_addrs, int window_ms = 2000);

private:
  void RunPunchAsync(const std::string& introducer_peer_key, const std::string& target_peer_id,
                     const std::vector<std::string>& my_addrs, int window_ms, const std::string& reason,
                     std::function<void(PunchRoe)> on_done, PeerReachRole role = PeerReachRole::Peer);
  PunchRoe RunPunch(const std::string& introducer_peer_key, const std::string& target_peer_id,
                    const std::vector<std::string>& my_addrs, int window_ms, const std::string& reason);
  /** Non-teardown SM work on the IO strand. */
  void PostStrand(std::function<void()> fn) { runtime_.PostToIo(std::move(fn)); }
  /** Teardown lane — Close / on_done (AmpRuntime::PostDeferred). */
  void PostDeferred(std::function<void()> fn) { runtime_.PostDeferred(std::move(fn)); }

  bool AllowsTarget(const std::string& peer_id) const {
    return AllowsDirect(disclosure_.load(std::memory_order_acquire), peer_id);
  }

  pp::amp::AmpRuntime& runtime_;
  std::atomic<bool> stopped_{true};
  std::atomic<const AddressDisclosureGate*> disclosure_{nullptr};
};

} // namespace pp::mesh
