// What a DHT node answers a lookup (DhtClient::Rpc as FindPeer runs it): each record is B's answer to A's next
// request — find_peer_result with its records and closer peers (PeerRoutingRecordFromObject, the record's relays
// extension, VerifyPeerRoutingRecord), errors — through common::TryParseObject.
// support/answered.cpp sets the client up.

#include "support/answered.h"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  pp::mesh::fuzz::AskDht({data, size});
  return 0;
}
