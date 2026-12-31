#pragma once

#include "amp/link/AmpRuntime.h"
#include "common/metrics/MetricsRegistry.h"
#include "mesh/types/AddressDisclosure.h"
#include "mesh/reachability/punch/PunchLinkOps.h"
#include "mesh/reachability/punch/PunchTypes.h"
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pp::mesh {

/**
 * Serving side of Amp coordinated punch (`kAmpPunchProtocolId`, H009 / L3.25a–c), both inbound
 * roles:
 * - introducer: an initiator's `connect` → open a punch channel to the target over a link to it that
 *   is up now, `offer`, collect its candidates, then `sync` both ends (each led by the address this
 *   node observes for it). It serves a connect only over that link and starts no dial: with none up,
 *   or off (SetIntroducer), a `connect` is refused as `target_unknown`, so the initiator asks another;
 * - target: an introducer's `offer` → reply with our candidates, then on `sync` burst-dial the
 *   initiator and report the winner.
 * Strand model as AmpPunchCoordinator (docs/THREADING.md): frame handlers only PostToIo; teardown via
 * PostDeferred; never Tick / Drive from SM work.
 */
class PunchServer {
public:
  explicit PunchServer(pp::amp::AmpRuntime& runtime, MetricsRegistry& metrics = MetricsRegistry::Global());
  ~PunchServer();

  PunchServer(const PunchServer&) = delete;
  PunchServer& operator=(const PunchServer&) = delete;

  void Start();
  void Stop();
  bool IsStarted() const { return started_; }

  /** Candidates this node offers as a punch target (sanitized). */
  void SetLocalCandidateAddrs(std::vector<std::string> addrs);
  const std::vector<std::string>& LocalCandidateAddrs() const { return local_addrs_; }
  /**
   * As the target, answer only initiators this gate allows — answering sends them our addresses and bursts from our IP.
   * Null = answer everyone. Not owned; outlives this.
   */
  void SetAddressDisclosure(const AddressDisclosureGate* gate);
  /**
   * Introduce linked peers to each other (on by default). Off: a punch target only — a `connect` is refused as
   * `target_unknown` (an introducer that cannot reach the target), so the initiator asks another introducer. Any thread.
   */
  void SetIntroducer(bool on);
  bool Introduces() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  pp::amp::AmpRuntime& runtime_;
  std::vector<std::string> local_addrs_;
  bool started_ = false;
};

} // namespace pp::mesh
