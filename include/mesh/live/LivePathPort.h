#pragma once

#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AmpGuest.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/ProtocolPort.h"
#include "mesh/connectivity/MeshPort.h"
#include "mesh/reach/PeerReachCoordinator.h"

#include <chrono>
#include <memory>
#include <string>

namespace pp::mesh {

/**
 * Policies one per class, as the call layer's coordinator opened a call's: control `CallMediaControlChannelPolicy`
 * (RealtimeControl: reliable, keeps a standby's link hot) first, media `CallMediaChannelPolicy` (Realtime: best
 * effort). The class is on the wire; the answering port binds each inbound channel with its class's policy. A helper
 * for a product whose session is a call's shape; never a default (v12).
 */
pp::amp::PortPolicies LivePathPolicies();

/**
 * The protocol a session's paths carry (v11.5): the product's id and its policies by class — one for `RealtimeControl`
 * (the control channel; the path messages ride it) and one for `Realtime` (media), which the live paths open by. No
 * default (v12): the mesh names no product protocol, the caller names its own.
 */
struct LivePathProtocol {
  std::string protocol_id;
  pp::amp::PortPolicies policies;
};
/** Whether `protocol` can carry a session's paths: an id, and a policy for RealtimeControl and for Realtime. */
bool IsLivePathProtocol(const LivePathProtocol& protocol);

/**
 * Where a call's paths come from: one port of the product's protocol (LivePathProtocol) — serve it, open on a link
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
 * Amp's port of `guest` for `protocol` as the live paths' port, with no reach: an open to a peer takes a Connected
 * link to it (a direct one over a relayed one; only a relayed one with `exclude_direct`), or dials its key. For hosts
 * with no mesh reach (the in-memory harnesses, tools). The guest's runtime outlives the port. Null when `protocol`
 * cannot carry a session's paths (IsLivePathProtocol).
 */
std::shared_ptr<LivePathPort> AmpLivePathPort(const pp::amp::AmpGuest& guest, const LivePathProtocol& protocol);
/** Deprecated (v14.12), goes at the next major: AmpLivePathPort(runtime.Guest(), protocol). */
std::shared_ptr<LivePathPort> AmpLivePathPort(pp::amp::AmpRuntime& runtime, const LivePathProtocol& protocol);

/** On the lane: the kind of `link` to `peer_id` now (Unknown: it is not up). */
PeerLinkKind LivePathLinkKind(const pp::amp::AmpGuest& guest, const std::string& peer_id, pp::amp::LinkHandle link);
/** Deprecated (v14.12), goes at the next major: LivePathLinkKind(runtime.Guest(), peer_id, link). */
PeerLinkKind LivePathLinkKind(const pp::amp::AmpRuntime& runtime, const std::string& peer_id, pp::amp::LinkHandle link);

} // namespace pp::mesh
