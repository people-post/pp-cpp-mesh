#pragma once

#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/ProtocolPort.h"
#include "mesh/connectivity/MeshPort.h"
#include "mesh/reach/PeerReachCoordinator.h"

#include <chrono>
#include <memory>
#include <string>

namespace pp::mesh {

/** The protocol a call's control and media share (comms' kLivePairProtocolId, pp-cpp-core's kRealtimeProtocolId). */
inline constexpr const char* kLivePathsProtocolId = "/pp/realtime/1.0.0";

/**
 * The port's policies, one per class, as LiveLinkCoordinator opened them: control `CallMediaControlChannelPolicy`
 * (RealtimeControl: reliable, keeps a standby's link hot — K008) first, media `CallMediaChannelPolicy` (Realtime: best
 * effort). The class is on the wire; the answering port binds each inbound channel with its class's policy.
 */
pp::amp::PortPolicies LivePathPolicies();

/**
 * Where a call's paths come from: one port of `/pp/realtime/1.0.0` with LivePathPolicies() — serve it, open on a link
 * with a class, reach a peer and open with a class. `MeshPort` is that port in a product (`MeshLivePathPort`); a host
 * without a mesh's reach — a harness, a tool — uses Amp's port (`AmpLivePathPort`). Callbacks on the Amp lane; the
 * methods are called there by `LivePaths` (Serve / StopServing: setup and teardown).
 */
class LivePathPort {
public:
  virtual ~LivePathPort() = default;

  virtual bool Serve(pp::amp::ProtocolPort::Inbound on_inbound) = 0;
  virtual void StopServing() = 0;
  /** Open on the one link `link` names, with class `cls`'s policy. */
  virtual void Open(pp::amp::LinkHandle link, pp::amp::ChannelClass cls, std::chrono::milliseconds within,
                    pp::amp::PortHandlers handlers, MeshPortOpenCb done) = 0;
  /**
   * Reach `peer_id` as `request` says, then open with class `cls`'s policy on the link the reach settled on (by PeerId:
   * a direct link over a relayed one; on the relayed link when `request.exclude_direct`). The answer says the link's
   * kind.
   */
  virtual void Open(const std::string& peer_id, const PeerReachRequest& request, pp::amp::ChannelClass cls,
                    std::chrono::milliseconds within, pp::amp::PortHandlers handlers, MeshPortOpenCb done) = 0;
};

/** The mesh's port (`MeshConnectivity::Port(kLivePathsProtocolId, LivePathPolicies())`) as the live paths' port. */
std::shared_ptr<LivePathPort> MeshLivePathPort(std::shared_ptr<MeshPort> port);

/**
 * Amp's port of `runtime` as the live paths' port, with no reach: an open to a peer takes a Connected link to it (a
 * direct one over a relayed one; only a relayed one with `exclude_direct`), or dials its key. For hosts with no mesh
 * reach (the in-memory harnesses, tools). `runtime` outlives the port.
 */
std::shared_ptr<LivePathPort> AmpLivePathPort(pp::amp::AmpRuntime& runtime);

/** On the lane: the kind of `link` to `peer_id` now (Unknown: it is not up). */
PeerLinkKind LivePathLinkKind(const pp::amp::AmpRuntime& runtime, const std::string& peer_id, pp::amp::LinkHandle link);

} // namespace pp::mesh
