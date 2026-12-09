#include "mesh/reachability/punch/PunchBurst.h"

#include <iterator>
#include <utility>

namespace pp::mesh {

bool PeerAlreadyConnectedDirect(const pp::amp::MeshRuntime& runtime, const std::string& peer_id) {
  if (peer_id.empty()) {
    return false;
  }
  // Nested/circuit carrier links must not short-circuit punch (L3.25c upgrade-from-circuit).
  return runtime.IsConnectedToPeerId(peer_id);
}

void PrimeThenBurst(pp::amp::MeshRuntime& runtime, std::vector<std::string> multiaddrs,
                    const std::chrono::milliseconds window, pp::amp::MeshRuntime::BurstDialCb on_done) {
  pp::amp::BurstDialOptions options;
  options.primer_ttls.assign(std::begin(kPunchPrimerTtls), std::end(kPunchPrimerTtls));
  options.hold = kPunchPrimerHold;
  runtime.BurstDial(multiaddrs, window, std::move(on_done), std::move(options));
}

} // namespace pp::mesh
