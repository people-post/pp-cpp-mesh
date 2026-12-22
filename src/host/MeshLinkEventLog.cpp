#include "mesh/host/MeshLinkEventLog.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/IoLaneMutex.h"

#include "common/LogText.h"
#include "common/Logger.h"
#include "common/metrics/MetricsRegistry.h"
#include "mesh/shared/LogKey.h"

#include <algorithm>
#include <cstdio>
#include <span>
#include <sstream>

namespace pp::mesh {

namespace {

logging::Logger& MeshLinkLog() {
  static logging::Logger logger = logging::getLogger("MeshLink");
  return logger;
}

const char* PathKindName(const pp::amp::LinkPathKind kind) {
  switch (kind) {
    case pp::amp::LinkPathKind::Punched:
      return "punched";
    case pp::amp::LinkPathKind::Carrier:
      return "carrier";
    case pp::amp::LinkPathKind::Direct:
      break;
  }
  return "direct";
}

/** Operator metrics (links): lifecycle counts, no peer identities. */
void CountLinkEvent(MetricsRegistry& r, const pp::amp::LinkEvent& event) {
  switch (event.kind) {
    case pp::amp::LinkEvent::Kind::Connected:
      r.Counter("pp_link_connects_total", "Amp links connected, by path and direction.",
                {{"path", PathKindName(event.path_kind)}, {"direction", event.outbound ? "outbound" : "inbound"}})
          .Inc();
      break;
    case pp::amp::LinkEvent::Kind::Dropped:
      r.Counter("pp_link_drops_total", "Amp links dropped, by reason; stage=attempt never connected.",
                {{"reason", pp::amp::LinkDropReasonName(event.reason)},
                 {"stage", event.was_connected ? "connected" : "attempt"}})
          .Inc();
      break;
    case pp::amp::LinkEvent::Kind::PathChanged:
      r.Counter("pp_link_path_changes_total", "Amp link remote endpoint migrations.").Inc();
      break;
    case pp::amp::LinkEvent::Kind::DialFailed:
      r.Counter("pp_link_dial_failures_total", "Amp dials that missed every candidate, by reason.",
                {{"reason", pp::amp::LinkDropReasonName(event.reason)}})
          .Inc();
      break;
  }
}

} // namespace

std::string FormatLinkEndpointForLog(const pp::adp::IpEndpoint& endpoint) {
  std::ostringstream out;
  if (endpoint.family == pp::adp::IpEndpoint::Family::V4) {
    out << static_cast<int>(endpoint.addr[0]) << '.' << static_cast<int>(endpoint.addr[1]) << '.'
        << static_cast<int>(endpoint.addr[2]) << '.' << static_cast<int>(endpoint.addr[3]);
  } else {
    out << '[';
    for (int i = 0; i < 8; ++i) {
      char group[8];
      std::snprintf(group, sizeof(group), "%x", (endpoint.addr[2 * i] << 8) | endpoint.addr[2 * i + 1]);
      out << (i ? ":" : "") << group;
    }
    out << ']';
  }
  out << ':' << endpoint.port;
  return out.str();
}

LinkEndpointPublished PublishedAmong(const std::vector<std::string>& multiaddrs) {
  std::vector<pp::adp::IpEndpoint> endpoints;
  for (const std::string& multiaddr : multiaddrs) {
    if (auto parsed = pp::amp::ParseAdpMultiaddr(multiaddr); parsed && !parsed->IsHostname()) {
      endpoints.push_back(parsed->endpoint);
    }
  }
  return [endpoints = std::move(endpoints)](const pp::adp::IpEndpoint& endpoint) {
    return std::any_of(endpoints.begin(), endpoints.end(), [&](const pp::adp::IpEndpoint& published) {
      return published.family == endpoint.family && published.addr == endpoint.addr && published.port == endpoint.port;
    });
  };
}

std::string LogLinkEndpoint(const pp::adp::IpEndpoint& endpoint, const bool published) {
  const auto how = published ? logging::Published::kYes : logging::Published::kNo;
  if (endpoint.family == pp::adp::IpEndpoint::Family::V4) {
    const uint32_t host_order =
        (static_cast<uint32_t>(endpoint.addr[0]) << 24) | (static_cast<uint32_t>(endpoint.addr[1]) << 16) |
        (static_cast<uint32_t>(endpoint.addr[2]) << 8) | static_cast<uint32_t>(endpoint.addr[3]);
    return logging::LogIpv4(host_order, endpoint.port, how);
  }
  return logging::LogIpv6(std::span<const uint8_t, 16>(endpoint.addr), endpoint.port, how);
}

std::string FormatLinkEventForLog(const pp::amp::LinkEvent& event, const LinkEndpointPublished& published) {
  const auto log_endpoint = [&published](const pp::adp::IpEndpoint& endpoint) {
    return LogLinkEndpoint(endpoint, published && published(endpoint));
  };
  std::ostringstream out;
  out << "link " << pp::amp::LinkEventKindName(event.kind) << " key=" << LogKey(event.dial_key)
      << " peer=" << (event.peer_id.empty() ? "-" : logging::LogId(event.peer_id))
      << " path=" << PathKindName(event.path_kind) << " dir=" << (event.outbound ? "out" : "in")
      << " id=" << event.handle.id.value << '.' << event.handle.generation;
  if (event.previous_remote) {
    out << " from=" << log_endpoint(*event.previous_remote);
  }
  if (event.remote) {
    out << (event.previous_remote ? " to=" : " remote=") << log_endpoint(*event.remote);
  }
  if (event.kind == pp::amp::LinkEvent::Kind::Dropped) {
    out << " reason=" << pp::amp::LinkDropReasonName(event.reason)
        << " was_connected=" << (event.was_connected ? 1 : 0);
    if (event.last_rx_age_ms >= 0) {
      out << " last_rx_age_ms=" << event.last_rx_age_ms;
    }
    if (event.keepalive_interval_ms > 0) {
      out << " keepalive_ms=" << event.keepalive_interval_ms; // 0: a cold link — its silence meant idle
    }
  } else if (event.kind == pp::amp::LinkEvent::Kind::DialFailed) {
    out << " reason=" << pp::amp::LinkDropReasonName(event.reason);
  }
  return out.str();
}

void InstallMeshLinkEventLog(pp::amp::AmpRuntime& runtime, LinkEndpointPublished published) {
  (void)runtime.AddLinkEventListener([published = std::move(published)](const pp::amp::LinkEvent& event) {
    const std::string line = FormatLinkEventForLog(event, published);
    // A cold link (no keepalive) that went quiet was idle, not lost: its close is news, not a warning.
    const bool idle_close = event.reason == pp::amp::LinkDropReason::ConnectionDead && event.keepalive_interval_ms == 0;
    if (event.kind == pp::amp::LinkEvent::Kind::DialFailed) {
      MeshLinkLog().warning << line;
    } else if (event.kind != pp::amp::LinkEvent::Kind::Dropped) {
      MeshLinkLog().info << line;
    } else if (event.was_connected && idle_close) {
      MeshLinkLog().info << line;
    } else if (event.was_connected) {
      MeshLinkLog().warning << line;
    } else {
      MeshLinkLog().debug << line;
    }
  });
}

void InstallMeshLinkMetrics(pp::amp::AmpRuntime& runtime, MetricsRegistry& metrics) {
  (void)runtime.AddLinkEventListener([&metrics](const pp::amp::LinkEvent& event) { CountLinkEvent(metrics, event); });
  // Round trips (acks of first sends) into one histogram; the observer runs on the io strand.
  MetricHistogram& rtt =
      metrics.Histogram("pp_amp_rtt_seconds", "Amp round trips (acks of never-retransmitted reliable packets).",
                        {0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1, 2.5});
  pp::amp::IoLaneMutex::SetupScope setup; // installed with the host: may wait off the lane (#816)
  runtime.WithIoLock(
      [&]() { runtime.SetRttObserver([&rtt](int64_t rtt_ms) { rtt.Observe(static_cast<double>(rtt_ms) / 1000.0); }); });
}

} // namespace pp::mesh
