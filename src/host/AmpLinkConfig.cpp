#include "mesh/host/AmpLinkConfig.h"

#include "amp/link/PeerId.h"

#include <algorithm>

namespace pp::mesh {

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

MeshLimits PresetFor(const MeshRole role) {
  using std::chrono::milliseconds;
  using std::chrono::seconds;
  MeshLimits limits;
  const pp::amp::PeerLinkConfig amp_defaults;
  const bool serving = role == MeshRole::ServingNode;
  limits.max_links = serving ? kServerMaxLinks : amp_defaults.max_links;
  limits.max_pending_inbound = serving ? kServerMaxPendingInbound : amp_defaults.max_pending_inbound;
  switch (role) {
    case MeshRole::Phone:
      limits.per_source = 32;
      limits.max_sources = 4096;
      limits.opens = 32;
      break;
    case MeshRole::Desktop:
      limits.per_source = 64;
      limits.max_sources = 4096;
      limits.opens = 64;
      break;
    case MeshRole::ServingNode:
      limits.per_source = 256;
      limits.max_sources = 16384;
      limits.opens = 2048;
      break;
  }
  limits.per_association = 256;
  limits.min_rekey_interval = seconds(10);
  // The same for every role: both ends of a link must be as patient (an end that let go discards the other's packets).
  limits.unanswered_send_window = milliseconds(15000);
  limits.turn_budget = milliseconds(10);
  // A live session's paths' timers (MeshLimits' live-path fields; a session's own timers are its owner's to match).
  limits.active_heartbeat = milliseconds(500);
  limits.standby_heartbeat = milliseconds(10000);
  limits.active_silence_failover = milliseconds(1500);
  limits.active_silence_lost = milliseconds(3000);
  limits.reconnect_window = milliseconds(30000);
  limits.migrate_timeout = milliseconds(5000);
  return limits;
}

MeshLimits EffectiveLimits(const MeshLimits& preset, const MeshLimits& overrides) {
  MeshLimits limits = preset;
  const auto over = [](auto& field, const auto& with) {
    if (with) {
      field = with;
    }
  };
  over(limits.max_links, overrides.max_links);
  over(limits.max_pending_inbound, overrides.max_pending_inbound);
  if (overrides.max_links && !overrides.max_pending_inbound && limits.max_pending_inbound) {
    // A table sized alone keeps its pending handshakes under half of it: a flood still cannot fill it.
    limits.max_pending_inbound = std::min(*limits.max_pending_inbound, std::max<size_t>(1, *overrides.max_links / 2));
  }
  over(limits.per_source, overrides.per_source);
  over(limits.max_sources, overrides.max_sources);
  over(limits.per_association, overrides.per_association);
  over(limits.opens, overrides.opens);
  over(limits.min_rekey_interval, overrides.min_rekey_interval);
  over(limits.unanswered_send_window, overrides.unanswered_send_window);
  over(limits.turn_budget, overrides.turn_budget);
  over(limits.active_heartbeat, overrides.active_heartbeat);
  over(limits.standby_heartbeat, overrides.standby_heartbeat);
  over(limits.active_silence_failover, overrides.active_silence_failover);
  over(limits.active_silence_lost, overrides.active_silence_lost);
  over(limits.reconnect_window, overrides.reconnect_window);
  over(limits.migrate_timeout, overrides.migrate_timeout);
  return limits;
}

MeshLimits EffectiveLimits(const MeshRole role, const MeshLimits& overrides) {
  return EffectiveLimits(PresetFor(role), overrides);
}

pp::amp::PeerLinkConfig MakeMeshLinkConfig(const MeshLimits& limits) {
  pp::amp::PeerLinkConfig config;
  config.peer_id_from_identity = pp::amp::PeerIdFromIdentityKey;
  config.keepalive_hot_interval = kProductHotKeepaliveInterval;
  config.keepalive_warm_interval = kProductWarmKeepaliveInterval;
  config.max_links = limits.max_links.value_or(config.max_links);
  config.max_pending_inbound = limits.max_pending_inbound.value_or(config.max_pending_inbound);
  config.budgets.pre_session.per_source = limits.per_source.value_or(0);
  config.budgets.pre_session.max_sources = limits.max_sources.value_or(0);
  config.budgets.pre_session.window_ms = 1000;
  config.budgets.pre_session.per_association = limits.per_association.value_or(0);
  config.budgets.opens.per_window = limits.opens.value_or(0);
  config.budgets.opens.window_ms = 1000;
  config.budgets.min_rekey_interval = limits.min_rekey_interval.value_or(std::chrono::milliseconds(0));
  config.unanswered_send_window = limits.unanswered_send_window.value_or(config.unanswered_send_window);
  return config;
}

pp::amp::PeerLinkConfig MakeMeshLinkConfig(const MeshRole role) {
  return MakeMeshLinkConfig(EffectiveLimits(role));
}

} // namespace pp::mesh
