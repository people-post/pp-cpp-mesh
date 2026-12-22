#pragma once

#include "common/metrics/MetricsRegistry.h"
#include "mesh/host/MeshHostViews.h"

#include <vector>

namespace pp::mesh {

/**
 * The mesh's own protocols as `pp_amp_channels_open`'s `protocol` labels: directory, dht, reach, punch, circuit,
 * circuit_carrier, datagram_relay.
 */
const std::vector<MetricLabelKey>& MeshChannelProtocolLabels();

/**
 * One operator snapshot written as the mesh's scrape-time operator metrics (v14.8): reachability, links, Amp's
 * datagrams, budgets and traffic classes, open channels by protocol, and the circuit relay, media relay and DHT
 * services' load. The reachability series are always written (`unknown` while Amp is down); the Amp series only while
 * it runs; a service's only while it is up. Every series name, help text and label set is part of the mesh's API:
 * dashboards read them, so a change is a deliberate rename with every reader told first.
 *
 * `service_protocols`: a host's own services' protocol ids and labels, counted beside the mesh's own
 * (MeshChannelProtocolLabels); any other protocol a peer opens counts as `other`, so the label set never grows.
 */
void WriteMeshOperatorMetrics(MetricsRegistry& registry, const MeshOperatorSnapshot& snap,
                              const std::vector<MetricLabelKey>& service_protocols = {});

} // namespace pp::mesh
