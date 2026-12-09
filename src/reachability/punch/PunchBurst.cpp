#include "mesh/reachability/punch/PunchBurst.h"

namespace pp::mesh {

bool PeerAlreadyConnectedDirect(const pp::amp::MeshRuntime& runtime, const std::string& peer_id) {
  if (peer_id.empty()) {
    return false;
  }
  // Nested/circuit carrier links must not short-circuit punch (L3.25c upgrade-from-circuit).
  return runtime.IsConnectedToPeerId(peer_id);
}

} // namespace pp::mesh
