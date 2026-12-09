#pragma once

#include "amp/L3/ChannelPolicy.h"
#include "amp/link/ProtocolPort.h"
#include "common/SerialExecutor.h"
#include "mesh/reach/PeerReachCoordinator.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>

namespace pp::mesh {

class MeshConnectivity;
class MeshHost;

/** What a reach's failure means to a port's caller (docs/HOST_API.md's PortOpenErr, Amp's). */
pp::amp::PortOpenErr PortOpenErrOf(PeerReachCoordinator::Err err);
/** The reach failure's name, as a port's failure message carries it ("… [NoEndpoint]"). */
const char* PeerReachErrName(PeerReachCoordinator::Err err);

/**
 * A protocol to a peer: the mesh's half of the protocol port (pp-dude CR031 step 4c-4; Amp's `ProtocolPort` is the
 * other half, a protocol on a link). The same shape as Amp's: serve a protocol id, open it to a peer, warm a peer.
 * An open REACHES the peer first — direct dial, punch or relay circuit, with the bootstrap-seed park every product
 * reach needs (a same-LAN peer's private address is dialed only with it) — then opens through Amp's port by the
 * peer's PeerId, never by the link the reach found: Amp's port picks the peer's Connected link, a direct one over a
 * relayed one (Amp v7.5), so a channel opened while relayed stays on its link when a direct one lands later, and the
 * next open goes direct (the lab's L4).
 *
 * Made by `MeshConnectivity::Port` (null when the mesh is not wired). A port belongs to one wiring: a rewire or a
 * stop (`Wire`, `ResetDialRegistry`, `InvalidateAsyncOps`, `ResetAfterMeshStop`, `Clear`) detaches it — its opens
 * in flight answer LinkGone, later opens answer LinkGone and Serve returns false. Make a new port after a rewire.
 * A detached port touches nothing of the mesh, so it may outlive it.
 *
 * Threading: Open, Warm and ClearWarm may be called from any thread (they post to the mesh's io lane); callbacks run
 * on the io lane (a detach answers the opens in flight inside its edge, on the lane when there is one). Serve and
 * StopServing are setup and teardown, as Amp's.
 */
class MeshPort : public std::enable_shared_from_this<MeshPort> {
public:
  ~MeshPort();
  MeshPort(const MeshPort&) = delete;
  MeshPort& operator=(const MeshPort&) = delete;

  const std::string& ProtocolId() const { return protocol_id_; }
  const pp::amp::ChannelPolicy& Policy() const { return policy_; }

  /**
   * Serve the protocol (Amp's port: each channel a peer opens arrives bound). False when another port of the runtime
   * serves it already, or when this port is detached.
   */
  bool Serve(pp::amp::ProtocolPort::Inbound on_inbound);
  /** Stop serving (those open stay with their holders). Idempotent; a detach does it. */
  void StopServing();
  bool IsServing() const;

  /**
   * Open the protocol to `peer_id`: reach the peer, then open through Amp's port by its PeerId. The session is bound
   * with `handlers` at once; `done` is told once, on the io lane, within `within`: the channel, or one PortOpenErr
   * for the whole open (the reach's failures sorted as PortOpenErrOf says, the reach's name in the message). A peer
   * with no address, no link and no relay or introducer to find it through answers NoAddress at once.
   */
  void Open(const std::string& peer_id, std::chrono::milliseconds within, pp::amp::PortHandlers handlers,
            pp::amp::PortOpenCb done);

  /** Keep the peer's link up while idle (Amp's MarkWarm), and stop. Nothing once detached. */
  void Warm(const std::string& peer_id);
  void ClearWarm(const std::string& peer_id);

  /** Detached (by a rewire or a stop): every open answers LinkGone. */
  bool Detached() const;

private:
  friend class MeshConnectivity;
  struct Attempt;
  using AttemptPtr = std::shared_ptr<Attempt>;

  MeshPort(MeshConnectivity& connectivity, MeshHost& mesh, std::shared_ptr<pp::amp::ProtocolPort> amp,
           std::shared_ptr<pp::SerialExecutor> lane, std::string protocol_id, pp::amp::ChannelPolicy policy);

  /**
   * The wiring it was made for is going (MeshConnectivity's edges, on the lane while there is one): drop the reach
   * and Amp's port, answer the opens in flight LinkGone. Idempotent.
   */
  void Detach();

  /** On the lane: reach the peer, then open through Amp's port. */
  void OpenOnLane(const AttemptPtr& attempt, const std::string& peer_id, pp::amp::PortHandlers handlers);
  /** On the lane: the reach is done (`attempt` not answered yet); open by PeerId within what is left. */
  void OpenThroughAmp(const AttemptPtr& attempt, const std::string& peer_id, pp::amp::PortHandlers handlers);
  /**
   * On the lane: no address for the peer, no link to it, and no relay or introducer to find it through — the open
   * answers NoAddress at once instead of the reach waiting out its budget.
   */
  bool NothingToTry(const std::string& peer_id) const;
  /** On the lane: the port's reach coordinator, built from the connectivity's objects on first use. Null: detached. */
  PeerReachCoordinator* Reach();
  int64_t NowMs() const;
  void Forget(const AttemptPtr& attempt);

  const std::string protocol_id_;
  const pp::amp::ChannelPolicy policy_;
  const std::shared_ptr<pp::SerialExecutor> lane_;

  mutable std::mutex mu_;                      // a leaf: never held while calling out
  MeshConnectivity* connectivity_ = nullptr;   // mu_; null once detached
  MeshHost* mesh_ = nullptr;                   // mu_; null once detached
  std::shared_ptr<pp::amp::ProtocolPort> amp_; // mu_; null once detached
  std::unordered_set<AttemptPtr> pending_;     // mu_: the opens not answered yet
  bool detached_ = false;                      // mu_

  /** The lane's: one reach coordinator per port, made on first Open, destroyed by Detach (or with the port). */
  std::unique_ptr<PeerReachCoordinator> reach_;
};

} // namespace pp::mesh
