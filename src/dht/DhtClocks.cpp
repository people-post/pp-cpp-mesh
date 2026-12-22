#include "mesh/dht/DhtClocks.h"

#include "common/Utilities.h"

namespace pp::mesh {

int64_t DhtClocks::WallMs() const {
  return wall_ms ? wall_ms() : util::NowUnixMs();
}

int64_t DhtClocks::SteadyMs() const {
  return steady_ms ? steady_ms() : util::MonotonicNowMs();
}

} // namespace pp::mesh
