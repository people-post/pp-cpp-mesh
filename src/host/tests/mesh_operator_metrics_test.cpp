#include "mesh/host/MeshOperatorMetrics.h"

#include "amp/L3/TrafficClass.h"
#include "common/metrics/MetricsRegistry.h"
#include "crypto/MlDsa.h"
#include "mesh/host/MeshHost.h"
#include "mesh/l4/shared/L4ProtocolIds.h"
#include "mesh/reachability/punch/PunchTypes.h"

#include <gtest/gtest.h>

#include <sstream>
#include <string>

// The mesh's scrape-time operator metrics: every series name, help text and label set is the mesh's API (dashboards
// read them), so this pins each byte of them.

namespace pp::mesh {
namespace {

/** The rendered exposition without the values: HELP and TYPE lines, then each series' name and labels. */
std::string Shape(MetricsRegistry& registry) {
  std::istringstream in(registry.RenderPrometheus());
  std::string out;
  for (std::string line; std::getline(in, line);) {
    if (line.rfind('#', 0) != 0) {
      line = line.substr(0, line.rfind(' '));
    }
    out += line + '\n';
  }
  return out;
}

/** Every optional part set: the shape of a serving node's full scrape. */
MeshOperatorSnapshot FullSnapshot() {
  MeshOperatorSnapshot snap;
  snap.running = true;
  snap.links = 3;
  snap.open_channels_by_protocol = {{kAmpPunchProtocolId, 1}, {"/a/host/service/1.0.0", 2}, {"/unknown/1", 4}};
  snap.parked_relays = 1;
  snap.circuit_relay = CircuitRelayRuntimeStats{};
  snap.media_relay = MediaRelayRuntimeStats{};
  snap.dht = DhtOpsStats{};
  return snap;
}

constexpr const char* kFullShape =
    R"(# HELP pp_amp_budget_refusals_total What Amp's per-peer budgets turned away or held, by reason (datagrams, channel opens, rekeys).
# TYPE pp_amp_budget_refusals_total counter
pp_amp_budget_refusals_total{reason="over_source"}
pp_amp_budget_refusals_total{reason="over_association"}
pp_amp_budget_refusals_total{reason="opens_refused"}
pp_amp_budget_refusals_total{reason="rekeys_held"}
pp_amp_budget_refusals_total{reason="rekey_acks_ignored"}
# HELP pp_amp_bytes_total Amp UDP datagram bytes, by direction.
# TYPE pp_amp_bytes_total counter
pp_amp_bytes_total{direction="sent"}
pp_amp_bytes_total{direction="received"}
# HELP pp_amp_channels_open Open Amp L3 channels across all links, by protocol.
# TYPE pp_amp_channels_open gauge
pp_amp_channels_open{protocol="directory"}
pp_amp_channels_open{protocol="dht"}
pp_amp_channels_open{protocol="reach"}
pp_amp_channels_open{protocol="punch"}
pp_amp_channels_open{protocol="circuit"}
pp_amp_channels_open{protocol="circuit_carrier"}
pp_amp_channels_open{protocol="datagram_relay"}
pp_amp_channels_open{protocol="a_service"}
pp_amp_channels_open{protocol="other"}
# HELP pp_amp_datagrams_rejected_total Received datagrams no association took (bad HMAC / decode).
# TYPE pp_amp_datagrams_rejected_total counter
pp_amp_datagrams_rejected_total
# HELP pp_amp_datagrams_total Amp UDP datagrams, by direction.
# TYPE pp_amp_datagrams_total counter
pp_amp_datagrams_total{direction="sent"}
pp_amp_datagrams_total{direction="received"}
# HELP pp_amp_reliable_packets_total Amp reliable packets: first sends, retransmits, and given up after the retry cap.
# TYPE pp_amp_reliable_packets_total counter
pp_amp_reliable_packets_total{event="sent"}
pp_amp_reliable_packets_total{event="retransmitted"}
pp_amp_reliable_packets_total{event="lost"}
# HELP pp_amp_traffic_bytes_total Amp frame bytes sent, by traffic class.
# TYPE pp_amp_traffic_bytes_total counter
pp_amp_traffic_bytes_total{class="control"}
pp_amp_traffic_bytes_total{class="audio"}
pp_amp_traffic_bytes_total{class="interactive"}
pp_amp_traffic_bytes_total{class="live_video"}
pp_amp_traffic_bytes_total{class="messages"}
pp_amp_traffic_bytes_total{class="foreground_transfer"}
pp_amp_traffic_bytes_total{class="background"}
pp_amp_traffic_bytes_total{class="forwarded"}
# HELP pp_amp_traffic_frames_total Amp frames by traffic class: sent, of those waited in the send queue, refused, deadline dropped.
# TYPE pp_amp_traffic_frames_total counter
pp_amp_traffic_frames_total{class="control",event="sent"}
pp_amp_traffic_frames_total{class="control",event="waited"}
pp_amp_traffic_frames_total{class="control",event="refused"}
pp_amp_traffic_frames_total{class="control",event="deadline_dropped"}
pp_amp_traffic_frames_total{class="audio",event="sent"}
pp_amp_traffic_frames_total{class="audio",event="waited"}
pp_amp_traffic_frames_total{class="audio",event="refused"}
pp_amp_traffic_frames_total{class="audio",event="deadline_dropped"}
pp_amp_traffic_frames_total{class="interactive",event="sent"}
pp_amp_traffic_frames_total{class="interactive",event="waited"}
pp_amp_traffic_frames_total{class="interactive",event="refused"}
pp_amp_traffic_frames_total{class="interactive",event="deadline_dropped"}
pp_amp_traffic_frames_total{class="live_video",event="sent"}
pp_amp_traffic_frames_total{class="live_video",event="waited"}
pp_amp_traffic_frames_total{class="live_video",event="refused"}
pp_amp_traffic_frames_total{class="live_video",event="deadline_dropped"}
pp_amp_traffic_frames_total{class="messages",event="sent"}
pp_amp_traffic_frames_total{class="messages",event="waited"}
pp_amp_traffic_frames_total{class="messages",event="refused"}
pp_amp_traffic_frames_total{class="messages",event="deadline_dropped"}
pp_amp_traffic_frames_total{class="foreground_transfer",event="sent"}
pp_amp_traffic_frames_total{class="foreground_transfer",event="waited"}
pp_amp_traffic_frames_total{class="foreground_transfer",event="refused"}
pp_amp_traffic_frames_total{class="foreground_transfer",event="deadline_dropped"}
pp_amp_traffic_frames_total{class="background",event="sent"}
pp_amp_traffic_frames_total{class="background",event="waited"}
pp_amp_traffic_frames_total{class="background",event="refused"}
pp_amp_traffic_frames_total{class="background",event="deadline_dropped"}
pp_amp_traffic_frames_total{class="forwarded",event="sent"}
pp_amp_traffic_frames_total{class="forwarded",event="waited"}
pp_amp_traffic_frames_total{class="forwarded",event="refused"}
pp_amp_traffic_frames_total{class="forwarded",event="deadline_dropped"}
# HELP pp_amp_traffic_queue_delay_ms How long a class's frames waited to be sent (ms; bucket bound), by quantile, since start.
# TYPE pp_amp_traffic_queue_delay_ms gauge
pp_amp_traffic_queue_delay_ms{class="control",quantile="0.5"}
pp_amp_traffic_queue_delay_ms{class="control",quantile="0.95"}
pp_amp_traffic_queue_delay_ms{class="audio",quantile="0.5"}
pp_amp_traffic_queue_delay_ms{class="audio",quantile="0.95"}
pp_amp_traffic_queue_delay_ms{class="interactive",quantile="0.5"}
pp_amp_traffic_queue_delay_ms{class="interactive",quantile="0.95"}
pp_amp_traffic_queue_delay_ms{class="live_video",quantile="0.5"}
pp_amp_traffic_queue_delay_ms{class="live_video",quantile="0.95"}
pp_amp_traffic_queue_delay_ms{class="messages",quantile="0.5"}
pp_amp_traffic_queue_delay_ms{class="messages",quantile="0.95"}
pp_amp_traffic_queue_delay_ms{class="foreground_transfer",quantile="0.5"}
pp_amp_traffic_queue_delay_ms{class="foreground_transfer",quantile="0.95"}
pp_amp_traffic_queue_delay_ms{class="background",quantile="0.5"}
pp_amp_traffic_queue_delay_ms{class="background",quantile="0.95"}
pp_amp_traffic_queue_delay_ms{class="forwarded",quantile="0.5"}
pp_amp_traffic_queue_delay_ms{class="forwarded",quantile="0.95"}
# HELP pp_circuit_parked_relays Relays holding a reservation for this node (rendezvous parking).
# TYPE pp_circuit_parked_relays gauge
pp_circuit_parked_relays
# HELP pp_circuit_relay_bytes_total Bytes spliced through circuit relay bridges (both directions).
# TYPE pp_circuit_relay_bytes_total counter
pp_circuit_relay_bytes_total
# HELP pp_circuit_relay_reservations Answerers parked on this relay.
# TYPE pp_circuit_relay_reservations gauge
pp_circuit_relay_reservations
# HELP pp_circuit_relay_tunnels Circuit relay tunnels open, by state.
# TYPE pp_circuit_relay_tunnels gauge
pp_circuit_relay_tunnels{state="bridged"}
pp_circuit_relay_tunnels{state="setup"}
# HELP pp_dht_asks_refused_here_total DHT walk asks this host refused itself (link caps, help pace).
# TYPE pp_dht_asks_refused_here_total counter
pp_dht_asks_refused_here_total
# HELP pp_dht_follow_asks_total DHT asks to an entry's peer for its own record when it linked in.
# TYPE pp_dht_follow_asks_total counter
pp_dht_follow_asks_total
# HELP pp_dht_follow_dropped_total DHT asks to an entry's peer dropped at the minute's ceiling.
# TYPE pp_dht_follow_dropped_total counter
pp_dht_follow_dropped_total
# HELP pp_dht_follow_moved_total DHT routing-table entries moved to the address of their peer's newer record.
# TYPE pp_dht_follow_moved_total counter
pp_dht_follow_moved_total
# HELP pp_dht_follow_not_newer_total DHT answers of an entry's peer whose record was no newer than held.
# TYPE pp_dht_follow_not_newer_total counter
pp_dht_follow_not_newer_total
# HELP pp_dht_follow_not_there_total DHT newer records of an entry's peer naming no address on the IP it linked in from.
# TYPE pp_dht_follow_not_there_total counter
pp_dht_follow_not_there_total
# HELP pp_dht_found_records DHT records cached that lookups found, served to nobody else.
# TYPE pp_dht_found_records gauge
pp_dht_found_records
# HELP pp_dht_inbound_rate_limited_total DHT requests refused by the per-peer rate limit.
# TYPE pp_dht_inbound_rate_limited_total counter
pp_dht_inbound_rate_limited_total
# HELP pp_dht_inbound_requests_total DHT requests served, by op.
# TYPE pp_dht_inbound_requests_total counter
pp_dht_inbound_requests_total{op="find_peer"}
pp_dht_inbound_requests_total{op="store"}
# HELP pp_dht_lookups_total DHT find_peer lookups issued.
# TYPE pp_dht_lookups_total counter
pp_dht_lookups_total
# HELP pp_dht_reach_gone_removed_total DHT routing-table entries removed as gone.
# TYPE pp_dht_reach_gone_removed_total counter
pp_dht_reach_gone_removed_total
# HELP pp_dht_reach_held_asked_elsewhere_total DHT asks to a held-down peer at an address it did not fail at.
# TYPE pp_dht_reach_held_asked_elsewhere_total counter
pp_dht_reach_held_asked_elsewhere_total
# HELP pp_dht_reach_marks_acted_on_total DHT acts on reach marks: a held-down peer passed over, or removed as gone.
# TYPE pp_dht_reach_marks_acted_on_total counter
pp_dht_reach_marks_acted_on_total
# HELP pp_dht_records DHT records cached.
# TYPE pp_dht_records gauge
pp_dht_records
# HELP pp_dht_store_rejected_total DHT stores rejected.
# TYPE pp_dht_store_rejected_total counter
pp_dht_store_rejected_total
# HELP pp_link_active Amp links in the link table.
# TYPE pp_link_active gauge
pp_link_active
# HELP pp_media_relay_participants Participants across hosted media relay sessions.
# TYPE pp_media_relay_participants gauge
pp_media_relay_participants
# HELP pp_media_relay_sessions Hosted media relay sessions with participants.
# TYPE pp_media_relay_sessions gauge
pp_media_relay_sessions
# HELP pp_reachability_signal Reachability probe signals (1 = true).
# TYPE pp_reachability_signal gauge
pp_reachability_signal{signal="dial_back_ok"}
pp_reachability_signal{signal="seed_dial_ok"}
pp_reachability_signal{signal="upnp_mapped"}
pp_reachability_signal{signal="public_ipv4"}
pp_reachability_signal{signal="global_ipv6"}
# HELP pp_reachability_status Reachability verdict (1 = current).
# TYPE pp_reachability_status gauge
pp_reachability_status{status="unknown"}
pp_reachability_status{status="checking"}
pp_reachability_status{status="reachable"}
pp_reachability_status{status="outbound_only"}
pp_reachability_status{status="blocked"}
)";

TEST(MeshOperatorMetricsTest, AFullScrapeHasEachSeriesByteForByte) {
  MetricsRegistry registry;
  WriteMeshOperatorMetrics(registry, FullSnapshot(), {{"/a/host/service/1.0.0", "a_service"}});
  EXPECT_EQ(Shape(registry), kFullShape);
}

// While Amp is down the snapshot is empty: the reachability series read `unknown`, and no Amp or service series exist.
TEST(MeshOperatorMetricsTest, WhileAmpIsDownOnlyTheReachabilitySeries) {
  MetricsRegistry registry;
  WriteMeshOperatorMetrics(registry, MeshOperatorSnapshot{});
  const std::string text = registry.RenderPrometheus();
  EXPECT_NE(text.find("pp_reachability_status{status=\"unknown\"} 1\n"), std::string::npos) << text;
  EXPECT_NE(text.find("pp_reachability_status{status=\"reachable\"} 0\n"), std::string::npos) << text;
  EXPECT_EQ(text.find("pp_link_active"), std::string::npos) << text;
  EXPECT_EQ(text.find("pp_amp_"), std::string::npos) << text;
  EXPECT_EQ(text.find("pp_dht_"), std::string::npos) << text;
}

// The open channels by protocol: the mesh's and the host's labels, every other protocol as `other`, each label present.
TEST(MeshOperatorMetricsTest, ChannelsCountByTheKnownLabelsAndTheRestAsOther) {
  MetricsRegistry registry;
  WriteMeshOperatorMetrics(registry, FullSnapshot(), {{"/a/host/service/1.0.0", "a_service"}});
  const std::string text = registry.RenderPrometheus();
  EXPECT_NE(text.find("pp_amp_channels_open{protocol=\"punch\"} 1\n"), std::string::npos) << text;
  EXPECT_NE(text.find("pp_amp_channels_open{protocol=\"a_service\"} 2\n"), std::string::npos) << text;
  EXPECT_NE(text.find("pp_amp_channels_open{protocol=\"other\"} 4\n"), std::string::npos) << text;
  EXPECT_NE(text.find("pp_amp_channels_open{protocol=\"dht\"} 0\n"), std::string::npos) << text;
}

std::string StartMesh(MeshHost& host) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  if (!keys) {
    return "keys";
  }
  MeshHostConfig config;
  config.mesh_enabled = true;
  config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
  config.host.device_ml_dsa_public_key = std::move(keys->public_key);
  auto started = host.Start(config);
  return started ? "" : started.error().message;
}

// A host turns the collector on: its registry's scrapes carry the mesh's series while the mesh runs, and again after
// the next Start.
TEST(MeshOperatorMetricsTest, AHostCollectsWhileItsMeshRuns) {
  MetricsRegistry registry;
  MeshHost host{MeshExecutors{}, registry};
  host.CollectOperatorMetrics();
  // Asked while stopped: the stopped mesh's empty snapshot, as a scrape of it reads.
  const std::string before = registry.RenderPrometheus();
  EXPECT_NE(before.find("pp_reachability_status{status=\"unknown\"} 1\n"), std::string::npos) << before;
  EXPECT_EQ(before.find("pp_link_active"), std::string::npos) << before;
  ASSERT_EQ(StartMesh(host), "");
  EXPECT_NE(registry.RenderPrometheus().find("pp_link_active 0\n"), std::string::npos);
  host.Stop();
  // The collector went with the mesh; the stopped mesh's snapshot was written once.
  const std::string after = registry.RenderPrometheus();
  EXPECT_NE(after.find("pp_reachability_status{status=\"unknown\"} 1\n"), std::string::npos) << after;

  MetricsRegistry second;
  MeshHost again{MeshExecutors{}, second};
  again.CollectOperatorMetrics();
  ASSERT_EQ(StartMesh(again), "");
  again.Stop();
  ASSERT_EQ(StartMesh(again), "");
  EXPECT_NE(second.RenderPrometheus().find("pp_link_active 0\n"), std::string::npos) << "on again at the next Start";
  again.Stop();
}

TEST(MeshOperatorMetricsTest, AHostThatDoesNotAskWritesNone) {
  MetricsRegistry registry;
  MeshHost host{MeshExecutors{}, registry};
  ASSERT_EQ(StartMesh(host), "");
  EXPECT_EQ(registry.RenderPrometheus().find("pp_link_active"), std::string::npos);
  host.Stop();
}

} // namespace
} // namespace pp::mesh
