// /pp-mesh/reach/punch/1.0.0 as a node serves it to anyone who opens the channel (PunchServer::HandleInboundOnLink):
// each record is a frame a stranger sends — offer, connect (the node as introducer), sync — through
// common::TryParseObject and DecodePunchOffer / DecodePunchConnect / DecodePunchSync.
// support/served.cpp sets the server up.

#include "support/served.h"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  (void)pp::mesh::fuzz::ServePunch({data, size});
  return 0;
}
