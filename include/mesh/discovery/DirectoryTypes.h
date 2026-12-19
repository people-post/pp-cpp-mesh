#pragma once

#include "mesh/types/DirectoryTypes.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace pp::mesh {

inline constexpr const char* kDirectoryProtocolId = "/pp-mesh/directory/1.0.0";
inline constexpr int kDirectoryWireVersion = 1;

struct AmpDirectoryProtocolConfig {
  std::string local_peer_id;
  /**
   * Amp dial keys (AmpRuntime::RegisterEndpoint) to query for list_mesh_nodes. A non-empty list is always exactly that list. Empty: the
   * mesh's own (MeshHost::DirectoryQueryPeerKeys, kept current) while derive_query_peers_when_empty, else none.
   */
  std::vector<std::string> query_peer_keys;
  /**
   * What an empty query_peer_keys means to MeshHost::ConfigureAmpDirectory: true (the default), the mesh derives them; false, none —
   * a host that asks nobody it did not name (v14.6.0). It says nothing about a non-empty list.
   */
  bool derive_query_peers_when_empty = true;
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
