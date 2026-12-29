#include "mesh/reachability/punch/PunchBurst.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace pp::mesh {

bool PeerAlreadyConnectedDirect(const pp::amp::AmpRuntime& runtime, const std::string& peer_id) {
  if (peer_id.empty()) {
    return false;
  }
  // Nested/circuit carrier links must not short-circuit punch (L3.25c upgrade-from-circuit).
  return runtime.IsConnectedToPeerId(peer_id);
}

std::chrono::milliseconds PunchBurstWindow(const std::chrono::milliseconds asked) {
  if (asked <= std::chrono::milliseconds::zero()) {
    return kPunchBurstDefaultWindow;
  }
  return std::min(asked, kPunchBurstMostWindow);
}

void PrimeThenBurst(pp::amp::AmpRuntime& runtime, std::vector<std::string> multiaddrs,
                    const std::chrono::milliseconds window, pp::amp::AmpRuntime::BurstDialCb on_done) {
  pp::amp::BurstDialOptions options;
  options.primer_ttls.assign(std::begin(kPunchPrimerTtls), std::end(kPunchPrimerTtls));
  options.hold = kPunchPrimerHold;
  // Bounded here, the one way every burst goes: a window a caller passes on from a peer cannot make it run for hours.
  runtime.BurstDial(multiaddrs, PunchBurstWindow(window), std::move(on_done), std::move(options));
}

} // namespace pp::mesh
