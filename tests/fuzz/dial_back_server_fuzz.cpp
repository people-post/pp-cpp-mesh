// /pp-mesh/reach/1.0.0 as a seed serves it to anyone who opens the channel (DialBackServer::HandleInboundOnLink): each
// record is a frame a stranger sends — a probe and its target multiaddrs — through common::TryParseObject.
// support/served.cpp sets the server up.

#include "support/served.h"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  (void)pp::mesh::fuzz::ServeDialBack({data, size});
  return 0;
}
