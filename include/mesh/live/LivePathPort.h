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

/**
 * The default protocol a session's control and media share: the call's (comms' kLivePairProtocolId, pp-cpp-core's
 * kRealtimeProtocolId). The mesh does not own it — a product names its own (LivePathProtocol); this is the default
 * while the call is the one product on the live paths.
 */
inline constexpr const char* kLivePathsProtocolId = "/pp/realtime/1.0.0";

/**
 * The port's policies, one per class, as LiveLinkCoordinator opened them: control `CallMediaControlChannelPolicy`
 * (RealtimeControl: reliable, keeps a standby's link hot — K008) first, media `CallMediaChannelPolicy` (Realtime: best
 * effort). The class is on the wire; the answering port binds each inbound channel with its class's policy.
 */
pp::amp::PortPolicies LivePathPolicies();

/**
 * The protocol a session's paths carry (v11.5; pp-dude capability-repos CR031): the product's id and its policies by
 * class — one for `RealtimeControl` (the control channel; the path messages ride it) and one for `Realtime` (media),
 * which the live paths open by. The defaults are the call's.
 */
struct LivePathProtocol {
  std::string protocol_id = kLivePathsProtocolId;
  pp::amp::PortPolicies policies = LivePathPolicies();
};
/** Whether `protocol` can carry a session's paths: an id, and a policy for RealtimeControl and for Realtime. */
bool IsLivePathProtocol(const LivePathProtocol& protocol);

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

/** The mesh's port (`MeshConnectivity::Port(protocol.protocol_id, protocol.policies)`) as the live paths' port. */
std::shared_ptr<LivePathPort> MeshLivePathPort(std::shared_ptr<MeshPort> port);

/**
 * Amp's port of `runtime` as the live paths' port, with no reach: an open to a peer takes a Connected link to it (a
 * direct one over a relayed one; only a relayed one with `exclude_direct`), or dials its key. For hosts with no mesh
 * reach (the in-memory harnesses, tools). `runtime` outlives the port.
 */
std::shared_ptr<LivePathPort> AmpLivePathPort(pp::amp::AmpRuntime& runtime);
/** The same for `protocol` (null when it cannot carry a session's paths: IsLivePathProtocol). */
std::shared_ptr<LivePathPort> AmpLivePathPort(pp::amp::AmpRuntime& runtime, const LivePathProtocol& protocol);

/** On the lane: the kind of `link` to `peer_id` now (Unknown: it is not up). */
PeerLinkKind LivePathLinkKind(const pp::amp::AmpRuntime& runtime, const std::string& peer_id, pp::amp::LinkHandle link);

} // namespace pp::mesh
