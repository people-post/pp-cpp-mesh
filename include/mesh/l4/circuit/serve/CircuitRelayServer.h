#pragma once

#include "amp/link/AmpRuntime.h"
#include "common/metrics/MetricsRegistry.h"
#include "mesh/l4/circuit/CircuitRelayTypes.h"
#include "mesh/l4/shared/RelayRuntimeStats.h"
#include "mesh/types/ServiceLoad.h"
#include <cstddef>
#include <memory>

namespace pp::mesh {

/**
 * Serving side of `/pp-mesh/circuit/1.0.0` on AmpRuntime: a relay that answers `op=bridge` (dial the target, then
 * splice the two legs) and `op=reserve` (park an answerer's channel so a later bridge to its PeerId needs no dial into
 * its NAT). Admission (scope, contacts, Standby limits) is decided here. MeshHost owns one when Amp is up; the protocol
 * handler is always registered and `SetServeInbound(false)` refuses new work.
 */
class CircuitRelayServer {
public:
  /** `metrics`: where it records (its MeshHost's registry). */
  explicit CircuitRelayServer(pp::amp::AmpRuntime& runtime, MetricsRegistry& metrics = MetricsRegistry::Global());
  ~CircuitRelayServer();

  CircuitRelayServer(const CircuitRelayServer&) = delete;
  CircuitRelayServer& operator=(const CircuitRelayServer&) = delete;

  void Start();
  void Stop();
  bool IsStarted() const;

  void SetAdmissionPolicy(CircuitRelayAdmissionPolicy policy);
  /**
   * Whether this node is unreachable from outside now (reachability OutboundOnly or Blocked), for a policy's
   * RelayStrangers::UnlessUnreachable; read at each admission. Unset: reachable. Any thread.
   */
  void SetUnreachable(std::function<bool()> unreachable);
  /** When false, inbound bridges / reserves are refused. */
  void SetServeInbound(bool serve);
  bool ServeInbound() const;
  /** Standby circuits served at once: relay-wide and per dialer PeerId (0 keeps the default). */
  void SetStandbyLimits(size_t max_standby, size_t max_per_dialer);
  /** Parked answerers and live bridges at most: the hard limits, and the 1.0 of their pressures (0 keeps the default). */
  void SetCapacity(size_t max_reservations, size_t max_tunnels);
  /**
   * This node's service levels (its MeshHost's): the server sets the park and
   * relay pressures it sees, says the level in every reply, and takes nothing
   * new while a level refuses it. Null: no levels said, the counts' hard limits
   * only.
   */
  void SetLoadMonitor(ServiceLoadMonitor* monitor);
  /** Tunnels bridged / still in setup, and parked reservations (aggregates only). Any thread. */
  CircuitRelayRuntimeStats RuntimeStats() const;

  /** Close every served tunnel and parked reservation. */
  void AbortInflight();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  pp::amp::AmpRuntime& runtime_;
};

} // namespace pp::mesh
