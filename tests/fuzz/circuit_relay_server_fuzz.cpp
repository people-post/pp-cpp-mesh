// /pp-mesh/circuit/1.0.0 as a relay serves it to anyone who opens the channel (CircuitRelayServer's inbound channel,
// HandleRequest): each record is a frame a stranger sends — reserve, bridge, and what follows on the channel — through
// common::TryParseObject.
// support/served.cpp sets the server up.

#include "support/served.h"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  (void)pp::mesh::fuzz::ServeCircuitRelay({data, size});
  return 0;
}
