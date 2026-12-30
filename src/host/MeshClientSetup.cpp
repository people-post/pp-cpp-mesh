#include "mesh/host/MeshClientSetup.h"

#include "mesh/dht/DhtTypes.h"
#include "mesh/discovery/DirectoryTypes.h"
#include "mesh/host/MeshHost.h"

#include <utility>

namespace pp::mesh {

void ConfigureDhtClient(MeshHost& host, DhtClientSetup setup) {
  const std::string local_peer_id = host.LocalPeerId();
  if (local_peer_id.empty()) {
    return; // Amp is down: no DHT to configure
  }
  AmpDhtProtocolConfig config;
  config.local_peer_id = local_peer_id;
  config.tunables = setup.tunables;
  config.query_peer_keys = std::move(setup.query_peer_keys); // unset: the mesh's own, kept current
  config.reach_held_down = std::move(setup.reach_held_down);
  config.lookup = setup.lookup;
  config.helpers = std::move(setup.helpers);
  config.helper_order = setup.helper_order;
  config.helper_order_secret = std::move(setup.helper_order_secret);
  // A client takes no part: it publishes nothing (no record, no relays), and it helps nobody.
  config.participate = false;
  host.ConfigureAmpDht(std::move(config));
  host.RefreshAmpDhtHosting(false);
}

void ConfigureDirectoryClient(MeshHost& host, DirectoryClientSetup setup) {
  const std::string local_peer_id = host.LocalPeerId();
  if (local_peer_id.empty()) {
    return; // Amp is down: no directory to configure
  }
  AmpDirectoryProtocolConfig config;
  config.local_peer_id = local_peer_id;
  config.query_peer_keys = std::move(setup.query_peer_keys); // unset: the mesh's own, kept current
  config.choose_query_peers = std::move(setup.choose_query_peers);
  host.ConfigureAmpDirectory(std::move(config));
  host.RefreshAmpDirectoryHosting(false);
}

} // namespace pp::mesh
