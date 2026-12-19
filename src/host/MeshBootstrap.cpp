#include "mesh/host/MeshBootstrap.h"

#include "mesh/host/MeshPorts.h"
#include "mesh/types/MeshHopDial.h"

#include <unordered_set>

namespace pp::mesh {

bool MeshRowOffers(const MeshDirectoryNode& row, const MeshSeedUse use) {
  switch (use) {
    case MeshSeedUse::Relay:
      return row.circuit_relay;
    case MeshSeedUse::Dht:
      return row.dht;
    case MeshSeedUse::Directory:
      return false;
  }
  return false;
}

std::vector<MeshSeed> EffectiveMeshSeeds(const std::vector<std::string>& configured,
                                         const std::vector<MeshDirectoryNode>& directory_rows) {
  return MeshSeedsFor(MeshSeedUse::Relay, configured, directory_rows);
}

std::vector<MeshSeed> MeshSeedsFor(const MeshSeedUse use, const std::vector<std::string>& configured,
                                   const std::vector<MeshDirectoryNode>& directory_rows) {
  std::vector<MeshSeed> seeds;
  std::unordered_set<std::string> seen;
  // A configured seed is the host's own choice wherever its address comes from: Configured and trusted, even when a
  // directory row (an org seed lists itself) gives the address and the place.
  std::unordered_set<std::string> configured_ids;
  for (const std::string& ma : configured) {
    if (const auto peer_id = PeerIdFromAdpMultiaddr(ma); peer_id && !peer_id->empty()) {
      configured_ids.insert(*peer_id);
    }
  }
  for (const MeshDirectoryNode& row : directory_rows) {
    if (row.peer_id.empty() || seen.contains(row.peer_id)) {
      continue;
    }
    if (!configured_ids.contains(row.peer_id) && !MeshRowOffers(row, use)) {
      continue; // asked only for what it says it offers; a configured seed whatever its row says
    }
    // Its own addresses (naming its PeerId) when it lists any, else whichever it lists: the preferred one for a dial.
    std::vector<std::string> own;
    for (const std::string& ma : row.multiaddrs) {
      if (PeerIdFromAdpMultiaddr(ma) == row.peer_id) {
        own.push_back(ma);
      }
    }
    std::string ma = PreferredDialMultiaddr(own.empty() ? row.multiaddrs : own);
    if (ma.empty() || !PeerIdFromAdpMultiaddr(ma)) {
      continue; // nothing to dial it at: a configured seed with that PeerId may stand in
    }
    seen.insert(row.peer_id);
    const bool is_configured = configured_ids.contains(row.peer_id);
    seeds.push_back({row.peer_id, std::move(ma),
                     is_configured ? MeshSeedOrigin::Configured : MeshSeedOrigin::DirectoryNode, is_configured});
  }
  for (const std::string& ma : configured) {
    const auto peer_id = PeerIdFromAdpMultiaddr(ma);
    if (!peer_id || peer_id->empty() || !seen.insert(*peer_id).second) {
      continue;
    }
    seeds.push_back({*peer_id, ma, MeshSeedOrigin::Configured, true});
  }
  return seeds;
}

std::vector<std::string> MeshQueryPeerKeys(const std::vector<std::string>& before, const std::vector<MeshSeed>& seeds,
                                           const std::vector<std::string>& after) {
  std::vector<std::string> keys;
  std::unordered_set<std::string> seen;
  const auto add = [&](const std::string& key) {
    if (!key.empty() && seen.insert(key).second) {
      keys.push_back(key);
    }
  };
  for (const std::string& key : before) {
    add(key);
  }
  for (const MeshSeed& seed : seeds) {
    add(seed.peer_id);
  }
  for (const std::string& key : after) {
    add(key);
  }
  return keys;
}

MeshNodeHit NodeHitFromDirectoryRow(const MeshDirectoryNode& row) {
  MeshNodeHit hit;
  hit.account_id = row.account_id;
  if (!row.nickname.empty()) {
    hit.nickname = row.nickname;
  }
  hit.entity_kind = row.entity_kind.empty() ? "mesh_node" : row.entity_kind;
  hit.seq = row.seq;
  hit.expires_at = row.expires_at;
  hit.capabilities.circuit_relay = row.circuit_relay;
  hit.capabilities.media_relay = row.media_relay;
  hit.capabilities.dht = row.dht;
  hit.capabilities.ledger_gateway = row.ledger_gateway;
  hit.amp_wire = row.amp_wire;
  hit.node_version = row.node_version;
  hit.features = row.features;
  hit.endpoints.push_back(DirectoryEndpoint{row.peer_id, row.multiaddrs, 0});
  return hit;
}

MeshNodeHit OwnNodeHit(const MeshOwnRow& own, const std::string& local_peer_id,
                       const std::vector<std::string>& addresses, const int amp_wire) {
  MeshNodeHit hit;
  hit.entity_kind = "mesh_node";
  hit.account_id = own.account_id;
  if (own.nickname && !own.nickname->empty()) {
    hit.nickname = own.nickname;
  }
  hit.signing_public_key_b64 = own.signing_public_key_b64;
  hit.kem_public_key_b64 = own.kem_public_key_b64;
  hit.kem_binding_b64 = own.kem_binding_b64;
  hit.capabilities = own.capabilities;
  hit.amp_wire = amp_wire;
  hit.node_version = own.node_version;
  hit.features = own.features;
  if (!local_peer_id.empty()) {
    hit.endpoints.push_back(DirectoryEndpoint{local_peer_id, addresses, 0});
  }
  return hit;
}

} // namespace pp::mesh
