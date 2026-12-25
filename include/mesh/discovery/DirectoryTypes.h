#pragma once

#include "mesh/types/DirectoryTypes.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {

inline constexpr const char* kDirectoryProtocolId = "/pp-mesh/directory/1.0.0";
inline constexpr int kDirectoryWireVersion = 1;

struct AmpDirectoryProtocolConfig {
  std::string local_peer_id;
  /**
   * Amp dial keys (AmpRuntime::RegisterEndpoint) to query for list_mesh_nodes. Unset (the default):
   * MeshHost::ConfigureAmpDirectory fills in the mesh's own (MeshHost::DirectoryQueryPeerKeys) and keeps them current.
   * Set, even empty: exactly that list, never derived — empty asks nobody (v16.0.0; before it, an empty list plus
   * `derive_query_peers_when_empty`). Assigning an empty vector compiles and asks nobody: it no longer means "the
   * mesh's own" (README, "Moving a pin to v16.0.0").
   */
  std::optional<std::vector<std::string>> query_peer_keys;
  /**
   * Which of `query_peer_keys` a list asks (in parallel; first answer wins). The owner's choice
   * from what reaching them has gone like (`MeshConnectivity::ChoosePeers`: up first, none known
   * gone). None: every key.
   */
  std::function<std::vector<std::string>(const std::vector<std::string>& keys)> choose_query_peers;
  /** Control-channel timeout (ms); default 5000. */
  int rpc_timeout_ms = 5000;
  int inbound_ops_per_peer_per_window = 30;
  int inbound_rate_window_seconds = 10;
};

/** Snapshot source for inbound list_mesh_nodes (a serving node's host). */
using AmpDirectoryNodesProvider = std::function<std::vector<MeshNodeHit>()>;

} // namespace pp::mesh
