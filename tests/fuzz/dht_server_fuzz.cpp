// /pp-mesh/dht/1.0.0 as a node serves it to anyone who opens the channel (DhtServer::HandleInboundOnLink): each record
// is a frame a stranger sends — ping, find_peer, store with its PeerRoutingRecord (PeerRoutingRecordFromObject,
// VerifyPeerRoutingRecord, the record's extension area) — through common::TryParseObject.
// support/served.cpp sets the server up.

#include "support/served.h"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  (void)pp::mesh::fuzz::ServeDht({data, size});
  return 0;
}
