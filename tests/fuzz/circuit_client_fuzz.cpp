// What a circuit relay answers (CircuitClientCoordinator::HandleAck and the tunnel after it): the first byte picks a
// reservation (even) or a bridge (odd); each record after it is the relay's answer to A's next frame.
// support/answered.cpp sets the client up.

#include "support/answered.h"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  pp::mesh::fuzz::AskCircuitRelay({data, size});
  return 0;
}
