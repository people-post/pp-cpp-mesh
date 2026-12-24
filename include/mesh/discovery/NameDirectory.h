#pragma once

#include "mesh/types/MeshConfigTypes.h"
#include "mesh/types/DirectoryTypes.h"
#include "common/Error.h"
#include "mesh/types/IDirectoryClient.h"

#include <cstdint>
#include <string>
#include <vector>

namespace pp::mesh {

/**
 * Normalized phone-book capabilities. HTTP / Amp / future chain providers map into this shape.
 */
struct NameCapabilities {
  bool circuit_relay = false;
  bool media_relay = false;
  bool dht = false;
  /** Prep for Phase C — no chain runtime required to advertise. */
  bool ledger_gateway = false;
};

/**
 * Stable name-directory record (frozen fields). `name` is the human key (prefer account_id); PeerId is mesh identity;
 * endpoints/multiaddrs are dial hints.
 */
struct NameRecord {
  std::string name;
  std::string account_id;
  std::string peer_id;
  std::vector<DirectoryEndpoint> endpoints;
  std::vector<std::string> multiaddrs;
  std::string entity_kind;
  NameCapabilities capabilities;
  int64_t seq = 0;
  std::string expires_at;
  std::string nickname;
  /** What the node says it runs (see MeshNodeHit): 0 / empty = not said. */
  int amp_wire = 0;
  std::string node_version;
  std::vector<std::string> features;
};

/**
 * The directory's service listings, as records (HTTP, Amp, or any IDirectoryClient). Since v16.0.0 it lists only: a
 * person's lookup (Resolve) is the people directory's (pp-specs DG008), not the mesh's.
 */
class INameDirectory {
public:
  virtual ~INameDirectory() = default;

  /**
   * List service records by kind (`mesh_node`, …).
   * Empty kind defaults to `mesh_node`.
   */
  virtual Roe<std::vector<NameRecord>> ListService(const std::string& kind) = 0;
};

NameCapabilities NameCapabilitiesFromAd(const MeshCapabilitiesAd& ad);
MeshCapabilitiesAd MeshCapabilitiesAdFromName(const NameCapabilities& caps);

NameRecord NameRecordFromMeshNodeHit(const MeshNodeHit& hit);

std::vector<NameRecord> NameRecordsFromMeshNodeHits(const std::vector<MeshNodeHit>& hits);

/** Flatten NameRecords to per-PeerId hop-cache rows (preserves the record's fields). */
std::vector<MeshDirectoryNode> MeshDirectoryNodesFromNameRecords(const std::vector<NameRecord>& records);

/** HTTP (or any IDirectoryClient) adapter for INameDirectory. */
class DirectoryClientNameDirectory : public INameDirectory {
public:
  explicit DirectoryClientNameDirectory(IDirectoryClient& directory);

  Roe<std::vector<NameRecord>> ListService(const std::string& kind) override;

private:
  IDirectoryClient& directory_;
};

} // namespace pp::mesh
