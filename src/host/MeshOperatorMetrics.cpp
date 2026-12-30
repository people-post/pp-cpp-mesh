#include "mesh/host/MeshOperatorMetrics.h"

#include "amp/link/Types.h"
#include "mesh/dht/DhtTypes.h"
#include "mesh/discovery/DirectoryTypes.h"
#include "mesh/l4/shared/L4ProtocolIds.h"
#include "mesh/reachability/Reachability.h"
#include "mesh/reachability/dial_back/DialBackTypes.h"
#include "mesh/reachability/punch/PunchTypes.h"

#include <algorithm>
#include <string>
#include <utility>

namespace pp::mesh {
namespace {

void WriteReachability(MetricsRegistry& r, const ReachabilitySnapshot& reach) {
  const char* status = "Reachability verdict (1 = current).";
  for (const ReachabilityStatus s :
       {ReachabilityStatus::Unknown, ReachabilityStatus::Checking, ReachabilityStatus::Reachable,
        ReachabilityStatus::OutboundOnly, ReachabilityStatus::Blocked}) {
    r.Gauge("pp_reachability_status", status, {{"status", ReachabilityStatusKey(s)}}).Set(reach.status == s ? 1 : 0);
  }
  const char* signal = "Reachability probe signals (1 = true).";
  const ReachabilitySignals& sig = reach.signals;
  r.Gauge("pp_reachability_signal", signal, {{"signal", "dial_back_ok"}}).Set(sig.dial_back_ok ? 1 : 0);
  r.Gauge("pp_reachability_signal", signal, {{"signal", "seed_dial_ok"}}).Set(sig.seed_dial_ok ? 1 : 0);
  r.Gauge("pp_reachability_signal", signal, {{"signal", "upnp_mapped"}}).Set(sig.upnp_mapped ? 1 : 0);
  r.Gauge("pp_reachability_signal", signal, {{"signal", "public_ipv4"}}).Set(sig.has_public_listen_ip ? 1 : 0);
  r.Gauge("pp_reachability_signal", signal, {{"signal", "global_ipv6"}}).Set(sig.has_global_ipv6 ? 1 : 0);
}

// What the links sent by traffic class (pp-specs traffic-classes TC012): whether priorities work shows in the frames
// that waited and in how long (each class's median and 95th percentile, from Amp's histogram's bucket bounds).
void WriteTraffic(MetricsRegistry& r, const pp::amp::TrafficStats& traffic) {
  const char* frames =
      "Amp frames by traffic class: sent, of those waited in the send queue, refused, deadline dropped.";
  const char* bytes = "Amp frame bytes sent, by traffic class.";
  const char* delay = "How long a class's frames waited to be sent (ms; bucket bound), by quantile, since start.";
  for (size_t i = 0; i < pp::amp::kTrafficClassCount; ++i) {
    const auto cls = static_cast<pp::amp::TrafficClass>(i);
    const std::string name = pp::amp::TrafficClassName(cls);
    const pp::amp::TrafficClassStats& c = traffic.Of(cls);
    r.Counter("pp_amp_traffic_frames_total", frames, {{"class", name}, {"event", "sent"}}).Mirror(c.frames);
    r.Counter("pp_amp_traffic_frames_total", frames, {{"class", name}, {"event", "waited"}}).Mirror(c.waited);
    r.Counter("pp_amp_traffic_frames_total", frames, {{"class", name}, {"event", "refused"}}).Mirror(c.refused);
    r.Counter("pp_amp_traffic_frames_total", frames, {{"class", name}, {"event", "deadline_dropped"}})
        .Mirror(c.deadline_drops);
    r.Counter("pp_amp_traffic_bytes_total", bytes, {{"class", name}}).Mirror(c.bytes);
    for (const auto& [q, label] : {std::pair{0.5, "0.5"}, std::pair{0.95, "0.95"}}) {
      r.Gauge("pp_amp_traffic_queue_delay_ms", delay, {{"class", name}, {"quantile", label}})
          .Set(static_cast<double>(std::max<int64_t>(0, c.DelayQuantileMs(q))));
    }
  }
}

void WriteChannels(MetricsRegistry& r, const std::unordered_map<std::string, size_t>& open,
                   const std::vector<MetricLabelKey>& service_protocols) {
  std::vector<MetricLabelKey> known = MeshChannelProtocolLabels();
  known.insert(known.end(), service_protocols.begin(), service_protocols.end());
  const char* help = "Open Amp L3 channels across all links, by protocol.";
  for (const auto& [label, count] : FixedLabelCounts(open, known)) {
    r.Gauge("pp_amp_channels_open", help, {{"protocol", label}}).Set(static_cast<double>(count));
  }
}

void WriteAmp(MetricsRegistry& r, const MeshOperatorSnapshot& snap,
              const std::vector<MetricLabelKey>& service_protocols) {
  // The link count is live; the open channels are as the io lane last counted them (each snapshot asks for the next),
  // so they are a scrape interval old (zeros before the first).
  r.Gauge("pp_link_active", "Amp links in the link table.").Set(static_cast<double>(snap.links));
  const pp::adp::EndpointStats& traffic = snap.datagrams;
  const char* datagrams = "Amp UDP datagrams, by direction.";
  const char* bytes = "Amp UDP datagram bytes, by direction.";
  const char* reliable = "Amp reliable packets: first sends, retransmits, and given up after the retry cap.";
  r.Counter("pp_amp_datagrams_total", datagrams, {{"direction", "sent"}}).Mirror(traffic.tx_datagrams);
  r.Counter("pp_amp_datagrams_total", datagrams, {{"direction", "received"}}).Mirror(traffic.rx_datagrams);
  r.Counter("pp_amp_bytes_total", bytes, {{"direction", "sent"}}).Mirror(traffic.tx_bytes);
  r.Counter("pp_amp_bytes_total", bytes, {{"direction", "received"}}).Mirror(traffic.rx_bytes);
  r.Counter("pp_amp_datagrams_rejected_total", "Received datagrams no association took (bad HMAC / decode).")
      .Mirror(traffic.rx_rejected);
  r.Counter("pp_amp_reliable_packets_total", reliable, {{"event", "sent"}}).Mirror(traffic.reliable_sent);
  r.Counter("pp_amp_reliable_packets_total", reliable, {{"event", "retransmitted"}}).Mirror(traffic.retransmits);
  r.Counter("pp_amp_reliable_packets_total", reliable, {{"event", "lost"}}).Mirror(traffic.reliable_lost);
  const pp::amp::PeerLinkBudgetStats& budgets = snap.budgets;
  const char* refused =
      "What Amp's per-peer budgets turned away or held, by reason (datagrams, channel opens, rekeys).";
  r.Counter("pp_amp_budget_refusals_total", refused, {{"reason", "over_source"}}).Mirror(budgets.over_source);
  r.Counter("pp_amp_budget_refusals_total", refused, {{"reason", "over_association"}}).Mirror(budgets.over_association);
  r.Counter("pp_amp_budget_refusals_total", refused, {{"reason", "opens_refused"}}).Mirror(budgets.opens_refused);
  r.Counter("pp_amp_budget_refusals_total", refused, {{"reason", "rekeys_held"}}).Mirror(budgets.rekeys_held);
  r.Counter("pp_amp_budget_refusals_total", refused, {{"reason", "rekey_acks_ignored"}})
      .Mirror(budgets.rekey_acks_ignored);
  WriteTraffic(r, snap.traffic);
  WriteChannels(r, snap.open_channels_by_protocol, service_protocols);
}

void WriteServices(MetricsRegistry& r, const MeshOperatorSnapshot& snap) {
  if (snap.parked_relays) {
    r.Gauge("pp_circuit_parked_relays", "Relays holding a reservation for this node (rendezvous parking).")
        .Set(static_cast<double>(*snap.parked_relays));
  }
  if (snap.circuit_relay) {
    const CircuitRelayRuntimeStats& load = *snap.circuit_relay;
    const char* tunnels = "Circuit relay tunnels open, by state.";
    r.Gauge("pp_circuit_relay_tunnels", tunnels, {{"state", "bridged"}}).Set(static_cast<double>(load.active_bridges));
    r.Gauge("pp_circuit_relay_tunnels", tunnels, {{"state", "setup"}}).Set(static_cast<double>(load.pending_tunnels));
    r.Gauge("pp_circuit_relay_reservations", "Answerers parked on this relay.")
        .Set(static_cast<double>(load.reservations));
    r.Counter("pp_circuit_relay_bytes_total", "Bytes spliced through circuit relay bridges (both directions).")
        .Mirror(load.bytes_relayed);
  }
  if (snap.media_relay) {
    const MediaRelayRuntimeStats& load = *snap.media_relay;
    r.Gauge("pp_media_relay_sessions", "Hosted media relay sessions with participants.")
        .Set(static_cast<double>(load.active_sessions));
    r.Gauge("pp_media_relay_participants", "Participants across hosted media relay sessions.")
        .Set(static_cast<double>(load.active_participants));
  }
  if (snap.dht) {
    const DhtOpsStats& ops = *snap.dht;
    const char* inbound = "DHT requests served, by op.";
    r.Gauge("pp_dht_records", "DHT records cached.").Set(static_cast<double>(ops.cached_records));
    r.Gauge("pp_dht_found_records", "DHT records cached that lookups found, served to nobody else.")
        .Set(static_cast<double>(ops.found_records));
    r.Counter("pp_dht_inbound_requests_total", inbound, {{"op", "find_peer"}}).Mirror(ops.inbound_find_peer);
    r.Counter("pp_dht_inbound_requests_total", inbound, {{"op", "store"}}).Mirror(ops.inbound_store);
    r.Counter("pp_dht_inbound_rate_limited_total", "DHT requests refused by the per-peer rate limit.")
        .Mirror(ops.inbound_rate_limited);
    r.Counter("pp_dht_store_rejected_total", "DHT stores rejected.").Mirror(ops.store_rejected);
    r.Counter("pp_dht_lookups_total", "DHT find_peer lookups issued.").Mirror(ops.find_peer_issued);
    r.Counter("pp_dht_asks_refused_here_total", "DHT walk asks this host refused itself (link caps, help pace).")
        .Mirror(ops.asks_refused_here);
    r.Counter("pp_dht_reach_marks_acted_on_total",
              "DHT acts on reach marks: a held-down peer passed over, or removed as gone.")
        .Mirror(ops.reach_marks_acted_on);
    r.Counter("pp_dht_reach_gone_removed_total", "DHT routing-table entries removed as gone.")
        .Mirror(ops.reach_gone_removed);
    r.Counter("pp_dht_reach_held_asked_elsewhere_total",
              "DHT asks to a held-down peer at an address it did not fail at.")
        .Mirror(ops.reach_held_asked_elsewhere);
    r.Counter("pp_dht_follow_asks_total", "DHT asks to an entry's peer for its own record when it linked in.")
        .Mirror(ops.follow_asks);
    r.Counter("pp_dht_follow_moved_total",
              "DHT routing-table entries moved to the address of their peer's newer record.")
        .Mirror(ops.follow_moved);
    r.Counter("pp_dht_follow_dropped_total", "DHT asks to an entry's peer dropped at the minute's ceiling.")
        .Mirror(ops.follow_dropped);
    r.Counter("pp_dht_follow_not_newer_total", "DHT answers of an entry's peer whose record was no newer than held.")
        .Mirror(ops.follow_not_newer);
    r.Counter("pp_dht_follow_not_there_total",
              "DHT newer records of an entry's peer naming no address on the IP it linked in from.")
        .Mirror(ops.follow_not_there);
    if (ops.help) {
      const char* walks = "DHT walks run for askers, by what the consumer said of the asker.";
      r.Counter("pp_dht_help_walks_total", walks, {{"asker", "known"}}).Mirror(ops.help_walks_known);
      r.Counter("pp_dht_help_walks_total", walks, {{"asker", "stranger"}}).Mirror(ops.help_walks_strangers);
      r.Gauge("pp_dht_help_walks_in_flight", "DHT walks for askers running now.")
          .Set(static_cast<double>(ops.help_in_flight));
      r.Counter("pp_dht_help_answered_held_total", "DHT walk asks answered from an earlier walk for the same asker.")
          .Mirror(ops.help_answered_held);
      r.Counter("pp_dht_help_deadline_answers_total", "DHT walk asks answered unfinished at their deadline.")
          .Mirror(ops.help_deadline_answers);
      r.Counter("pp_dht_help_waited_total", "DHT walk asks that waited for a walk for their asker still settling.")
          .Mirror(ops.help_waited);
      r.Counter("pp_dht_help_busy_total", "DHT walk asks answered unfinished at once: one already waited.")
          .Mirror(ops.help_busy);
      r.Counter("pp_dht_help_dials_paced_total", "DHT walks for askers: asks not dialled, past the pace to a network.")
          .Mirror(ops.help_dials_paced);
      r.Counter("pp_dht_help_not_looked_total",
                "DHT walks for askers that missed one of the closest, refused here: answered not walked.")
          .Mirror(ops.help_walks_not_looked);
      r.Counter("pp_dht_help_asks_total", "DHT walks for askers: their asks, and of those refused here.",
                {{"event", "asked"}})
          .Mirror(ops.help_asks);
      r.Counter("pp_dht_help_asks_total", "DHT walks for askers: their asks, and of those refused here.",
                {{"event", "refused_here"}})
          .Mirror(ops.help_asks_refused_here);
      const char* refused = "DHT walk asks refused, by the help limit that refused them.";
      r.Counter("pp_dht_help_refused_total", refused, {{"limit", "helper"}}).Mirror(ops.help_refused_helper);
      r.Counter("pp_dht_help_refused_total", refused, {{"limit", "strangers"}}).Mirror(ops.help_refused_strangers);
      r.Counter("pp_dht_help_refused_total", refused, {{"limit", "network"}}).Mirror(ops.help_refused_network);
      r.Counter("pp_dht_help_refused_total", refused, {{"limit", "asker"}}).Mirror(ops.help_refused_asker);
    }
  }
}

} // namespace

const std::vector<MetricLabelKey>& MeshChannelProtocolLabels() {
  static const std::vector<MetricLabelKey> labels = {
      {kDirectoryProtocolId, "directory"},
      {kDhtProtocolId, "dht"},
      {kReachProtocolId, "reach"},
      {kAmpPunchProtocolId, "punch"},
      {kCircuitProtocolId, "circuit"},
      {pp::amp::kAmpCircuitCarrierProtocolId, "circuit_carrier"},
      {kDatagramRelayProtocolId, "datagram_relay"},
  };
  return labels;
}

void WriteMeshOperatorMetrics(MetricsRegistry& registry, const MeshOperatorSnapshot& snap,
                              const std::vector<MetricLabelKey>& service_protocols) {
  WriteReachability(registry, snap.reachability);
  if (snap.running) {
    WriteAmp(registry, snap, service_protocols);
  }
  WriteServices(registry, snap);
}

} // namespace pp::mesh
