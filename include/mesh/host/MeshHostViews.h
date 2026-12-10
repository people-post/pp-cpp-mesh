#pragma once

#include "amp/L1/Types.h"
#include "amp/L3/TrafficClass.h"
#include "amp/link/Types.h"
#include "mesh/dht/AmpDhtProtocol.h"
#include "mesh/host/AmpLinkConfig.h"
#include "mesh/l4/shared/RelayRuntimeStats.h"
#include "mesh/reachability/ReachabilityEngine.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>

namespace pp::mesh {

/** The services a node serves: those it is to (MeshHostConfig::services), or now (MeshHost::Serving: started, taking work). */
struct MeshServing {
  bool circuit_relay = false;
  bool media_relay = false;
  bool dht = false;
  bool directory = false;
};

/** The wire versions this build speaks: Amp's own, and each mesh protocol's (local constants; nothing is sent). */
struct MeshWireVersions {
  int amp_wire = 0;
  int msh = 0;
  int dht = 0;
  int directory = 0;
  int circuit_relay = 0;
  int media_relay = 0;
  int dial_back = 0;
  int punch = 0;
};

/**
 * What an operator reads about one mesh (pp-node's metrics and status), in one copy from any thread. Empty while Amp
 * is down (`running` false). A service's own stats are set only while it is up.
 */
struct MeshOperatorSnapshot {
  bool running = false;
  std::string local_peer_id;
  /** The role it runs as (MeshRoleName for its name): its link table and Amp's budgets. */
  MeshRole role = MeshRole::Desktop;
  /** The limits it runs with (v12): the role's preset with the configuration's overrides applied, every field set. */
  MeshLimits limits{};
  MeshServing serving;
  ReachabilitySnapshot reachability;
  /** Links in the link table. */
  size_t links = 0;
  /** Open channels by protocol id, as the io lane last counted them (each snapshot asks for a fresh count). */
  std::unordered_map<std::string, size_t> open_channels_by_protocol;
  pp::adp::EndpointStats datagrams;
  pp::amp::PeerLinkBudgetStats budgets;
  /** What the links sent, by traffic class (Amp's TrafficByClass; pp-specs traffic-classes TC012). */
  pp::amp::TrafficStats traffic;
  /** Relays holding a reservation for this node. */
  std::optional<size_t> parked_relays;
  std::optional<CircuitRelayRuntimeStats> circuit_relay;
  std::optional<MediaRelayRuntimeStats> media_relay;
  std::optional<DhtOpsStats> dht;
  /** The share of the last second the pump spent driving (0..1). */
  double pump_busy_fraction = 0.0;
};

} // namespace pp::mesh
