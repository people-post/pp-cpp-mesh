#pragma once

#include "amp/link/AmpRuntime.h"
#include "mesh/reachability/dial_back/DialBackTypes.h"
#include "common/CodedFailure.h"
#include "common/Error.h"
#include <functional>
#include <string>
#include <vector>

namespace pp::mesh {

/**
 * Client side of Amp dial-back (`/pp-mesh/reach/1.0.0`, D8): ask a seed to dial our advertised
 * ADP listen multiaddrs, for reachability chrome.
 *
 * Prefer ProbeAsync (A022-style). Sync forms block their thread until the answer while the host's driver runs the lane: never on the lane, never on a
 * manually driven harness (its tests take the *Async form and pump).
 */
class DialBackClient {
public:
  using Err = DialBackErr;
  using Failure = DialBackFailure;
  using ProbeRoe = CodedRoe<DialBackProbeResult, Err>;

  /** Map immediate link-manager failure → dial-back Err (never inspect ADP/PeerLink codes). */
  static Failure WrapLinkFailure(const pp::amp::LinkFailure& child) { return WrapDialBackLinkFailure(child); }

  explicit DialBackClient(pp::amp::AmpRuntime& runtime);

  DialBackClient(const DialBackClient&) = delete;
  DialBackClient& operator=(const DialBackClient&) = delete;

  void Start() { started_ = true; }
  void Stop() { started_ = false; }
  bool IsStarted() const { return started_; }

  /**
   * Ask `seed_peer_key` (must have a registered ADP endpoint) to dial `target_multiaddrs`.
   * Non-blocking; completion via `on_done` (may run on Amp io or inline on the caller).
   */
  void ProbeAsync(const std::string& seed_peer_key, const std::vector<std::string>& target_multiaddrs,
                  std::function<void(ProbeRoe)> on_done, int timeout_ms = 8000);

  /** Blocks until ProbeAsync settles (tests / reachability worker). */
  ProbeRoe Probe(const std::string& seed_peer_key, const std::vector<std::string>& target_multiaddrs,
                 int timeout_ms = 8000);

private:
  pp::amp::AmpRuntime& runtime_;
  bool started_ = false;
};

} // namespace pp::mesh
