#pragma once

#include "common/Lifetime.h"
#include "common/Module.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/l4/media_relay/client/IMediaRelayClient.h"
#include "mesh/reach/MeshReachPorts.h"
#include "mesh/types/MeshExecutors.h"

#include <cstdint>
#include <memory>
namespace pp::mesh {

/**
 * What a relay user gets from the host to reach relays and talk to them (v14.12): the media_relay client, the dial
 * registry and the service reach (null: no circuit / punch fallback). A plain aggregate, so a test builds one without a
 * host. `objects_alive` / `objects_snap`: the owner's liveness for these raw pointers (`MeshConnectivity` and
 * `MeshMediaRelay` invalidate it before freeing them): a continuation after a service reach, which can take seconds,
 * checks `Live()` and fails instead of dereferencing freed objects. Null = ungated (tests). `work`: where a user
 * continues off the io lane after a service reach (the mesh's `work` executor; null = inline, tests).
 */
struct MediaRelayReachPorts {
  IMediaRelayClient* relay = nullptr;
  IDialRegistry* dial = nullptr;
  ICircuitHopReach* service_reach = nullptr;
  pp::Lifetime::Token objects_alive;
  uint64_t objects_snap = 0;
  std::shared_ptr<pp::Executor> work;

  bool Live() const { return !objects_alive || pp::Lifetime::Alive(objects_alive, objects_snap); }
};

/**
 * The media_relay client shared by calls (group hop) and broadcast, built on `MeshConnectivity` (its dial registry and
 * service reach reach the relays). One client session per mesh host.
 *
 * The owner sequences rewires: dependents holding `RelayClient()` (or `RelayReachPorts()`) must be
 * detached before `Wire`, `ResetRelayClient` or teardown replace it.
 *
 * Threading: where `MeshConnectivity`'s state lives (the wired mesh's io lane); lifecycle edges run
 * there through `MeshConnectivity::RunEdge` and the caller waits. `RelayClient()` /
 * `RelayReachPorts()` are read by consumers at their bind points.
 */
class MeshMediaRelay : public Module {
public:
  /** `connectivity` must outlive this. */
  explicit MeshMediaRelay(MeshConnectivity& connectivity);
  ~MeshMediaRelay() override;
  MeshMediaRelay(const MeshMediaRelay&) = delete;
  MeshMediaRelay& operator=(const MeshMediaRelay&) = delete;

  /** (Re)create the relay client from the running mesh. */
  void Wire();
  /** Tests / harness without MeshHost objects: `relay` stands in for the Amp client (not owned; null = the wired one). */
  void BindTestRelay(IMediaRelayClient* relay);
  void ResetRelayClient();
  /** Owner teardown. */
  void Clear();

  IMediaRelayClient* RelayClient() const { return test_relay_ ? test_relay_ : media_relay_client_.get(); }
  /** The media_relay client, the dial registry and the service reach, with their liveness (MediaRelayReachPorts). */
  MediaRelayReachPorts RelayReachPorts() const;
  /** Deprecated (v14.12), goes at the next major: RelayReachPorts. */
  MediaRelayReachPorts RelayAttachPorts() const { return RelayReachPorts(); }
  /** True when the mesh runs a started Amp media_relay coordinator. */
  bool AmpRelayAvailable() const;

private:
  MeshConnectivity& connectivity_;
  std::unique_ptr<IMediaRelayClient> media_relay_client_;
  IMediaRelayClient* test_relay_ = nullptr;
};

} // namespace pp::mesh
