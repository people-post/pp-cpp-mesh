#pragma once

#include "mesh/dht/DhtRecordCodec.h"
#include "mesh/dht/DhtTypes.h"

#include "amp/link/PeerId.h"

#include <functional>
#include <string>
#include <string_view>

namespace pp::mesh {

/**
 * Every way `record` names to its subject is held down here (docs/DHT.md § 4.4): its subject is held down, each
 * direct address in `multiaddrs` (one without `/p2p-circuit`, naming the subject's PeerId or none) is one the mark on
 * the subject holds, each relayed address (with `/p2p-circuit`) has its relay (the `/p2p/` before it) held at the
 * relay's address, and each relay its relays entry names (PeerRoutingRecordRelays) is held down. `capabilities` name
 * no way. `held_at(peer_id, address)`: the reach record holds the peer at that address (empty: holds it down at all).
 * A subject not held down, or any one way not held, is a way: false.
 */
inline bool DhtRecordNoWayHere(
    const PeerRoutingRecord& record,
    const std::function<bool(const std::string& peer_id, const std::string& address)>& held_at) {
  if (!held_at(record.peer_id, {})) {
    return false;
  }
  constexpr std::string_view kCircuit = "/p2p-circuit";
  for (const std::string& address : record.multiaddrs) {
    const size_t circuit = address.find(kCircuit);
    if (circuit == std::string::npos) {
      const std::string named = pp::amp::PeerIdFromMultiaddr(address);
      if ((named.empty() || named == record.peer_id) && !held_at(record.peer_id, address)) {
        return false;
      }
      continue;
    }
    const std::string relay_address = address.substr(0, circuit);
    const std::string relay = pp::amp::PeerIdFromMultiaddr(relay_address);
    if (!relay.empty() && relay != record.peer_id && !held_at(relay, relay_address)) {
      return false;
    }
  }
  for (const std::string& relay : PeerRoutingRecordRelays(record)) {
    if (!held_at(relay, {})) {
      return false;
    }
  }
  return true;
}

} // namespace pp::mesh
