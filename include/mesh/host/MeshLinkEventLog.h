#pragma once

#include "amp/link/LinkEvents.h"
#include "amp/link/AmpRuntime.h"

#include <functional>
#include <string>
#include <vector>

#include "common/metrics/MetricsRegistry.h"
namespace pp::mesh {

/**
 * `ip:port` / `[v6]:port`, whole (not a multiaddr): for a screen the operator reads (the parties), not a log line; a
 * log line writes LogLinkEndpoint.
 */
std::string FormatLinkEndpointForLog(const pp::adp::IpEndpoint& endpoint);

/** Whether an endpoint was published (pp-specs cpp-source-layout CS031): a log line writes a published one whole. */
using LinkEndpointPublished = std::function<bool(const pp::adp::IpEndpoint&)>;

/**
 * Published: the IP addresses among `multiaddrs` (with their ports), such as a host's configured seeds and the
 * addresses it advertises. A host name among them matches nothing.
 */
LinkEndpointPublished PublishedAmong(const std::vector<std::string>& multiaddrs);

/**
 * An endpoint as a log line carries it (CS031; common's logging::LogIpv4 / LogIpv6): whole when published or local
 * (private, link-local, loopback …), else its network part and port.
 */
std::string LogLinkEndpoint(const pp::adp::IpEndpoint& endpoint, bool published = false);

/**
 * One log line body for an Amp link event (without logger prefix): its key and peer id shortened (CS029), its
 * addresses by LogLinkEndpoint with `published` (none published when empty).
 */
std::string FormatLinkEventForLog(const pp::amp::LinkEvent& event, const LinkEndpointPublished& published = {});

/**
 * Log every Amp link event under the `MeshLink` logger: Connected / PathChanged at INFO, Dropped of a connected link at
 * WARNING (a cold link's idle close, connection-dead with no keepalive, at INFO: its silence meant idle), failed dial
 * attempts at WARNING, a drop of a link never connected at DEBUG (punch bursts create many). `published` says which
 * addresses a line writes whole. Listener lives as long as `runtime`.
 */
void InstallMeshLinkEventLog(pp::amp::AmpRuntime& runtime, LinkEndpointPublished published = {});

/**
 * Count every Amp link event in the operator metrics (links: connects, drops by reason / stage,
 * path changes) and feed its round trips into the RTT histogram. Listeners live as long as `runtime`.
 */
void InstallMeshLinkMetrics(pp::amp::AmpRuntime& runtime, MetricsRegistry& metrics);

} // namespace pp::mesh
