#pragma once

#include "mesh/types/DirectoryTypes.h"
#include "mesh/types/MeshConfigTypes.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {

/** Where an effective seed came from (pp-specs mesh-node-boundary MB001). */
enum class MeshSeedOrigin : uint8_t {
  /** The host's configured bootstrap peers (MeshHostConfig::bootstrap_peers). */
  Configured,
  /** A node of the directory the host knows (MeshHost::SetDirectoryRows). */
  DirectoryNode,
};

/** One effective seed: what the mesh registered and queries, and what a host's ranking and filters read. */
struct MeshSeed {
  std::string peer_id;
  /** Its address the mesh registered (a directory node's own, preferred for a dial). */
  std::string multiaddr;
  /** Configured when the host configured its PeerId (whatever entry gave the address); else DirectoryNode. */
  MeshSeedOrigin origin = MeshSeedOrigin::Configured;
  /** A trusted relay where a host relays only through trusted ones (trusted_relays_only): the configured seeds. */
  bool trusted_relay = false;
};

/** Where a host's own query peers go among the ones the mesh derives (MeshHost::AddQueryPeers). */
enum class MeshQueryPeerRank : uint8_t {
  /** Asked first (an app's configured directory providers). */
  BeforeDerived,
  /** Asked after the directory nodes and seeds. */
  AfterDerived,
};

/** What a host asks seeds for. A directory row counts for a use only if it says it offers it; a configured seed always. */
enum class MeshSeedUse : uint8_t {
  /** Relays, rendezvous, introducers (a hop policy, calls' relay ranking): a row that says `circuit_relay`. */
  Relay,
  /** DHT query peers: a row that says `dht`. */
  Dht,
  /** Directory query peers: no row (a row has no "serves the directory" ad); configured seeds only. */
  Directory,
};

/**
 * A host asks a node only for what the node says it offers. Every released publisher of a mesh row sends its ads,
 * so a row without one offers nothing. A seed the host's operator configured is asked whatever
 * its row says: the operator named it.
 */
bool MeshRowOffers(const MeshDirectoryNode& row, MeshSeedUse use);

/** The seeds for `use`: EffectiveMeshSeeds' order and rules, the directory's nodes kept only where MeshRowOffers. */
std::vector<MeshSeed> MeshSeedsFor(MeshSeedUse use, const std::vector<std::string>& configured,
                                   const std::vector<MeshDirectoryNode>& directory_rows);

/**
 * The effective seeds (MB001), the relay ones (MeshSeedUse::Relay, v14.5.0): the directory's nodes first — one per PeerId, each at its own preferred address (one
 * naming its PeerId, else any; a node with none usable leaves its PeerId to a configured seed) — then the configured
 * seeds not already there. A configured seed's PeerId is Configured and trusted wherever its entry comes from (an org
 * seed that lists itself in the directory keeps the directory's address and place). Only ADP addresses with a PeerId
 * count.
 */
std::vector<MeshSeed> EffectiveMeshSeeds(const std::vector<std::string>& configured,
                                         const std::vector<MeshDirectoryNode>& directory_rows);

/** The query peers: a host's first ones, then the seeds' PeerIds (in their order), then its last; each once. */
std::vector<std::string> MeshQueryPeerKeys(const std::vector<std::string>& before, const std::vector<MeshSeed>& seeds,
                                           const std::vector<std::string>& after);

/** A directory row as a node hit (what the directory serves for it): its fields as they came, one endpoint. */
MeshNodeHit NodeHitFromDirectoryRow(const MeshDirectoryNode& row);

/**
 * What a host says of itself in its directory row — what the mesh cannot know (MB002): the account and its keys and
 * binding (the mesh carries them, never verifies), a nickname, the services it offers, what it runs. The mesh adds the
 * PeerId, the addresses (MeshHost::AdvertisedAddresses), the wire version and the kind.
 */
struct MeshOwnRow {
  std::string account_id;
  std::optional<std::string> nickname;
  std::optional<std::string> signing_public_key_b64;
  std::optional<std::string> kem_public_key_b64;
  std::optional<std::string> kem_binding_b64;
  MeshCapabilitiesAd capabilities;
  std::string node_version;
  std::vector<std::string> features;
};

/** The host's own row: what it said, with its PeerId and addresses as one endpoint (none without a PeerId). */
MeshNodeHit OwnNodeHit(const MeshOwnRow& own, const std::string& local_peer_id,
                       const std::vector<std::string>& addresses, int amp_wire);

} // namespace pp::mesh
