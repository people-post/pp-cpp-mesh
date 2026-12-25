#pragma once

#include "mesh/types/MeshConfigTypes.h"
#include "mesh/types/MeshHopTypes.h"

#include <string>
#include <vector>

namespace pp::mesh {

/** BuildCircuitHopList's parts (mesh/reach/relays/CircuitHopList.h): the mesh's own, and its tests'. */

/** Collect infra mesh_node peers from directory cache. */
std::vector<MeshHopCandidate> CollectDirectoryHopCandidates(const std::vector<MeshDirectoryNode>& nodes);

/** Collect DHT-discovered infra peers; same node shape as directory. */
std::vector<MeshHopCandidate> CollectDhtHopCandidates(const std::vector<MeshDirectoryNode>& nodes);

/**
 * Circuit hop order: contacts → directory → seeds when `prefer_contacts`;
 * directory → seeds → contacts when false. Dedupes by peer_id (earlier tier wins).
 */
std::vector<MeshHopCandidate> OrderCircuitHops(std::vector<MeshHopCandidate> contacts,
                                               std::vector<MeshHopCandidate> directory,
                                               std::vector<MeshHopCandidate> dht, std::vector<MeshHopCandidate> seeds,
                                               bool prefer_contacts = true);

/** -1, 0, 1 comparing the numeric `MAJOR.MINOR.PATCH` of two versions (a pre-release suffix is ignored). */
int CompareNodeVersions(const std::string& a, const std::string& b);

} // namespace pp::mesh
