#include "mesh/host/AmpLinkConfig.h"

#include "amp/link/PeerId.h"

#include <algorithm>

namespace pp::mesh {

pp::amp::PeerLinkConfig MakeProductAmpLinkConfig(const AmpLinkTable table, const size_t server_links) {
  pp::amp::PeerLinkConfig config;
  config.peer_id_from_identity = pp::amp::PeerIdFromIdentityKey;
  config.keepalive_hot_interval = kProductHotKeepaliveInterval;
  config.keepalive_warm_interval = kProductWarmKeepaliveInterval;
  if (table == AmpLinkTable::Server) {
    config.max_links = server_links > 0 ? server_links : kServerMaxLinks;
    config.max_pending_inbound = std::min(kServerMaxPendingInbound, std::max<size_t>(1, config.max_links / 2));
  }
  return config;
}

const char* MeshRoleName(const MeshRole role) {
  switch (role) {
    case MeshRole::Desktop:
      return "desktop";
    case MeshRole::Phone:
      return "phone";
    case MeshRole::ServingNode:
      return "serving_node";
  }
  return "desktop";
}

MeshRoleBudgets BudgetsFor(const MeshRole role) {
  using std::chrono::milliseconds;
  using std::chrono::seconds;
  switch (role) {
    case MeshRole::Phone:
      return {.per_source = 32,
              .max_sources = 4096,
              .per_association = 256,
              .opens = 32,
              .min_rekey_interval = seconds(10),
              .turn_budget = milliseconds(10)};
    case MeshRole::Desktop:
      return {.per_source = 64,
              .max_sources = 4096,
              .per_association = 256,
              .opens = 64,
              .min_rekey_interval = seconds(10),
              .turn_budget = milliseconds(10)};
    case MeshRole::ServingNode:
      return {.per_source = 256,
              .max_sources = 16384,
              .per_association = 256,
              .opens = 2048,
              .min_rekey_interval = seconds(10)};
  }
  return {};
}

pp::amp::PeerLinkConfig MakeMeshLinkConfig(const MeshRole role, const size_t server_links) {
  pp::amp::PeerLinkConfig config = MakeProductAmpLinkConfig(
      role == MeshRole::ServingNode ? AmpLinkTable::Server : AmpLinkTable::Device, server_links);
  const MeshRoleBudgets budgets = BudgetsFor(role);
  config.budgets.pre_session.per_source = budgets.per_source;
  config.budgets.pre_session.max_sources = budgets.max_sources;
  config.budgets.pre_session.window_ms = 1000;
  config.budgets.pre_session.per_association = budgets.per_association;
  config.budgets.opens.per_window = budgets.opens;
  config.budgets.opens.window_ms = 1000;
  config.budgets.min_rekey_interval = budgets.min_rekey_interval;
  return config;
}

size_t AcceptedConnectionsFor(const pp::amp::PeerLinkConfig& config) {
  return std::max(kAmpDefaultAcceptedConnections, config.max_links + config.max_pending_inbound);
}

} // namespace pp::mesh
