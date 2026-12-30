#pragma once

#include "mesh/types/MeshConfigTypes.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {

class MeshHost;

/**
 * A client's DHT (README, "The host methods"; docs/DHT.md § 4.7): it looks peers up through its query peers and takes
 * no part. It publishes no record, holds no one else's, answers no request and walks for nobody.
 */
struct DhtClientSetup {
  /**
   * Amp dial keys to ask. Unset (the default; a braced `{}` is unset): the mesh's own (MeshHost::QueryPeerKeys), kept
   * current as the seeds and the directory change. Set: exactly that list, never derived; an empty one asks nobody.
   */
  std::optional<std::vector<std::string>> query_peer_keys;
  /**
   * The reach record holds this peer down (docs/DHT.md § 4.2, D5): the DHT neither dials nor keeps it (with no
   * `reach_gone`, held down is gone). Unset: no peer is ever held down. Called on the io lane: must not block.
   */
  std::function<bool(const std::string& peer_id)> reach_held_down;
  /**
   * The DHT's limits (docs/DHT.md § 4.7, the `MeshDhtConfig` table); each field at its default unless the caller sets
   * it. A client reads `find_peer_timeout_ms`, `max_concurrent_lookups`, `k_bucket_size` and the two
   * `soft_reputation_*`; `record_ttl_seconds` and the two `inbound_*` are read only by a host that takes part or
   * serves.
   */
  MeshDhtConfig tunables{};
};

/**
 * Configure `host`'s DHT as a client's (DhtClientSetup), and serve no DHT: a host that served it stops. The self
 * record is not published. Nothing while Amp is down; call it again after a start. On the threads MeshHost's
 * ConfigureAmpDht and RefreshAmpDhtHosting, which it calls, take.
 */
void ConfigureDhtClient(MeshHost& host, DhtClientSetup setup);

/** A client's directory (README, "The host methods"): it lists the mesh's nodes through its query peers. */
struct DirectoryClientSetup {
  /**
   * Amp dial keys to ask for the list. Unset (the default; a braced `{}` is unset): the mesh's own
   * (MeshHost::DirectoryQueryPeerKeys), kept current. Set: exactly that list, never derived; an empty one asks nobody.
   */
  std::optional<std::vector<std::string>> query_peer_keys;
  /**
   * Which of the query peers a list asks (`MeshConnectivity::ChoosePeers`: up first, none known gone); none chosen
   * asks nobody that time. Unset: every one. Called at each list, where it starts: must not block.
   */
  std::function<std::vector<std::string>(const std::vector<std::string>& keys)> choose_query_peers;
};

/**
 * Configure `host`'s directory as a client's (DirectoryClientSetup), and serve no directory: a host that served it
 * stops. Nothing while Amp is down; call it again after a start. On the threads MeshHost's ConfigureAmpDirectory
 * and RefreshAmpDirectoryHosting, which it calls, take.
 */
void ConfigureDirectoryClient(MeshHost& host, DirectoryClientSetup setup);

} // namespace pp::mesh
