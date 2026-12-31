#pragma once

#include "amp/L3/ChannelSession.h"
#include "amp/link/AmpRuntime.h"
#include "mesh/l4/circuit/CircuitBridgeTarget.h"
#include "mesh/l4/circuit/CircuitBundleLogic.h"
#include "mesh/l4/circuit/CircuitRelayTypes.h"
#include "mesh/l4/circuit/CircuitTunnelErr.h"
#include "mesh/types/ServiceLoad.h"

#include "amp/link/Types.h"
#include "common/CodedFailure.h"
#include "common/Error.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pp::mesh {

/** A bridge or reservation the relay accepted. */
struct CircuitTunnelBridgeResult {
  std::string resolved_multiaddr;
  /** Client circuit session after bridge ack (coordinator-owned; valid while Bridging). */
  std::shared_ptr<pp::amp::ChannelSession> session;
  /** The relay's ack said it forwards carriers by tier (`tiers`): a nested link over it may add a carrier per tier. */
  bool relay_takes_tiers = false;
};

/**
 * Client side of `/pp-mesh/circuit/1.0.0` on AmpRuntime: ask a relay to bridge to a target (`StartBridge`), or park on
 * a relay so it can bridge to us without dialing into our NAT (`StartReserve`). MeshHost Starts one whenever Amp is up.
 * Soft migration NAT adopts the bridged ChannelSession via AmpCircuitHopRegistry. No nested Pump; OpenChannel +
 * PostToIo callbacks only.
 */
class CircuitClientCoordinator {
public:
  using Err = CircuitTunnelErr;
  using Failure = CodedFailure<Err>;
  using BridgeRoe = CodedRoe<CircuitTunnelBridgeResult, Err>;

  using FrameHandler = pp::amp::ChannelSession::FrameHandler;
  using ClosedCallback = pp::amp::ChannelSession::ClosedCallback;
  using BridgeFinished = std::function<void(BridgeRoe)>;

  /** Reaching the relay failed (its OpenChannel): our code, the link's chain in `message`. */
  static Failure WrapLinkFailure(const pp::amp::LinkFailure& link);
  /** A relay's refusal (its ack's code). */
  static Failure FromRefusal(CircuitRefusal refusal, const std::string& relay_text);

  explicit CircuitClientCoordinator(pp::amp::AmpRuntime& runtime);
  ~CircuitClientCoordinator();

  CircuitClientCoordinator(const CircuitClientCoordinator&) = delete;
  CircuitClientCoordinator& operator=(const CircuitClientCoordinator&) = delete;

  void Start();
  void Stop();
  bool IsStarted() const;
  /** This device holds a reservation on `relay_peer_key` now (its renewals are
   * accepted even by a full relay). */
  bool HoldsReservation(const std::string& relay_peer_key) const;

  /** Cancel all in-flight / bridging tunnels and reservations (Leave / shutdown). */
  void AbortInflight();

  /**
   * Returns tunnel id immediately; completion via `on_finished` when Bridging or error.
   * Optional `on_payload` receives forwarded DATA after ack.
   *
   * A StartBridge or StartReserve refused at once (the service is not started, the relay has no endpoint, or a bridge
   * names no target) returns an empty id and still answers `on_finished` once, posted to the io lane, with the failure
   * (CircuitTunnelErr::NotStarted, RelayNoEndpoint or BadRequest).
   */
  CircuitTunnelId StartBridge(const std::string& relay_peer_key, const CircuitBridgeTarget& target,
                              FrameHandler on_payload = {}, ClosedCallback on_closed = {},
                              BridgeFinished on_finished = {}, int timeout_ms = 8000);

  /** Where the relays' own levels go as their replies say them (MeshHost's
   * PeerLoadBook); null: nowhere. */
  void SetPeerLoadBook(PeerLoadBook* book);
  /**
   * Park on relay until TTL / CancelTunnel so R can bridge to this PeerId without dialing into
   * NAT (answerer outbound Session).
   */
  CircuitTunnelId StartReserve(const std::string& relay_peer_key, BridgeFinished on_finished = {},
                               int timeout_ms = 30000);

  void CancelTunnel(CircuitTunnelId id);

  CircuitTunnelPhase Phase(CircuitTunnelId id) const;
  bool IsTunnelActive(CircuitTunnelId id) const;

  /** Relays holding a reservation for us now (parked: they can bridge dialers to this node). Any thread. */
  size_t ParkedRelayCount() const;
  /** Those relays' PeerIds, sorted: what a callee advertises so the dialer tries them first (H013). Any thread. */
  std::vector<std::string> ParkedRelays() const;
  /** Called on the IO thread after a relay starts or stops holding a reservation for us. */
  void SetOnParkedChanged(std::function<void()> on_changed);

  /** Tunnel records held (in setup, bridged or reserved). Any thread. */
  size_t TunnelCount() const;

  /** Bridging session (null if not ready). */
  std::shared_ptr<pp::amp::ChannelSession> Session(CircuitTunnelId id) const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  pp::amp::AmpRuntime& runtime_;
};

} // namespace pp::mesh
