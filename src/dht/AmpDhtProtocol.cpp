#include "mesh/dht/AmpDhtProtocol.h"

#include "common/ValueJson.h"

#include <unordered_map>

namespace pp::mesh {

AmpDhtProtocol::AmpDhtProtocol(pp::amp::AmpRuntime& runtime, WorkerPost post_worker, DhtClocks clocks)
    : clocks_(std::move(clocks)),
      store_(clocks_),
      found_(clocks_),
      client_(runtime, store_, found_, table_, clocks_),
      post_worker_(std::move(post_worker)),
      runtime_(runtime) {
  // Link events arrive on the io lane, as the DHT's own work runs (docs/DHT.md § 4.2b).
  link_events_ = runtime_.AddLinkEventListener([this](const pp::amp::LinkEvent& event) { client_.OnLinkEvent(event); });
}

AmpDhtProtocol::~AmpDhtProtocol() {
  runtime_.RemoveLinkEventListener(link_events_);
}

void AmpDhtProtocol::Configure(AmpDhtProtocolConfig config) {
  config_ = std::move(config);
  configured_ = true;
  reach_wired_.store(static_cast<bool>(config_.reach_held_down), std::memory_order_release);
  table_.Reset(config_.local_peer_id,
               config_.tunables.k_bucket_size > 0 ? static_cast<size_t>(config_.tunables.k_bucket_size) : 0);
  if (server_) {
    server_->Configure(config_);
  }
  client_.Configure(config_);
  ApplyServing();
}

void AmpDhtProtocol::SetServing(const bool serve) {
  serve_asked_ = serve;
  ApplyServing();
}

void AmpDhtProtocol::ApplyServing() {
  // A participant answers lookups and stores records: it serves, whatever the host said (a participant answering
  // nothing would sit in others' tables unanswering).
  const bool serve = serve_asked_ || config_.participate;
  if (serve && !server_) {
    auto server = std::make_unique<DhtServer>(
        runtime_, store_, table_,
        DhtServer::NoteHeardOnLink(
            [this](const std::string& peer_id, const pp::amp::LinkHandle link, const PeerRoutingRecord& record) {
              client_.NoteHeard(peer_id, link, record);
            }),
        post_worker_, clocks_);
    // A walk for an asker runs on the io lane, as the host's own lookups do; the server answers it by its deadline
    // whether or not the walk ends (docs/DHT.md § 8.2).
    server->SetHelpWalks(DhtServer::HelpWalks{
        [this](const std::string& asker, const std::string& target) -> std::optional<DhtServer::HelpHeld> {
          auto held = client_.HeldForAsker(asker, target);
          if (!held) {
            return std::nullopt;
          }
          return DhtServer::HelpHeld{std::move(held->record)};
        },
        [this](const std::string& asker, const std::string& target, const std::chrono::milliseconds budget,
               std::function<void(DhtServer::HelpWalked)> done) {
          runtime_.PostToIo(pp::amp::Named(
              "walk in the DHT for an asker", lane_calls_.Bind([this, asker, target, budget, done = std::move(done)] {
                client_.WalkForAsker(asker, target, budget, [done](DhtClient::HelpWalked walked) {
                  done(DhtServer::HelpWalked{std::move(walked.record), walked.walked});
                });
              })));
        }});
    if (configured_) {
      server->Configure(config_);
    }
    if (client_.IsStarted()) {
      server->Start();
    }
    std::lock_guard lock(server_mu_);
    server_ = std::move(server);
  }
  serving_.store(serve && server_ != nullptr, std::memory_order_release);
}

namespace {

void RefuseStopped(std::function<void(AmpDhtProtocol::FindPeerRoe)>& done) {
  done(AmpDhtProtocol::FindPeerRoe::error(
      AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::NotStarted, "dht service stopped")));
}

} // namespace

void AmpDhtProtocol::Start() {
  if (client_.IsStarted()) {
    return;
  }
  if (server_) {
    server_->Start();
  }
  client_.Start();
  pending_.Open();
  if (config_.participate) {
    Tick();
  }
}

void AmpDhtProtocol::Stop() {
  lane_calls_.InvalidateAndWait(); // a lookup still queued is not run; one running finishes first
  client_.Stop();
  // Every lookup not answered yet — queued, or in flight on links that may never call back — answers NotStarted.
  pending_.CloseAndAnswer(RefuseStopped);
  if (server_) {
    server_->Stop();
  }
}

void AmpDhtProtocol::FindPeer(const std::string& target_peer_id, std::function<void(FindPeerRoe)> on_done) {
  FindPeerOnLane(target_peer_id, false, std::move(on_done));
}

void AmpDhtProtocol::FindPeerAfterMiss(const std::string& target_peer_id, std::function<void(FindPeerRoe)> on_done) {
  FindPeerOnLane(target_peer_id, true, std::move(on_done));
}

void AmpDhtProtocol::FindPeerOnLane(const std::string& target_peer_id, const bool after_miss,
                                    std::function<void(FindPeerRoe)> on_done) {
  auto pending = pending_.Hold(std::move(on_done), RefuseStopped);
  if (!pending) {
    return; // stopped: answered at once
  }
  auto run = [this, target_peer_id, after_miss, pending]() {
    auto answer = [pending](FindPeerRoe found) { (void)pending->Answer(std::move(found)); };
    if (after_miss) {
      client_.FindPeerAfterMiss(target_peer_id, std::move(answer));
    } else {
      client_.FindPeer(target_peer_id, std::move(answer));
    }
  };
  if (runtime_.OnDriverThread()) {
    run();
    return;
  }
  runtime_.PostToIo(pp::amp::Named("find a peer in the DHT", lane_calls_.Bind(std::move(run))));
}

std::vector<PeerRoutingRecord> AmpDhtProtocol::SnapshotRecords() const {
  // One record per PeerId, chosen as DhtClient::Held chooses: the higher seq, the stored one on a tie.
  std::vector<PeerRoutingRecord> out = store_.Snapshot();
  std::unordered_map<std::string, size_t> index_of;
  for (size_t i = 0; i < out.size(); ++i) {
    index_of.emplace(out[i].peer_id, i);
  }
  for (PeerRoutingRecord& record : found_.Snapshot(DhtFoundRecords::kSelf)) {
    const auto [it, added] = index_of.emplace(record.peer_id, out.size());
    if (added) {
      out.push_back(std::move(record));
    } else if (record.seq > out[it->second].seq) {
      out[it->second] = std::move(record);
    }
  }
  return out;
}

DhtOpsStats AmpDhtProtocol::Stats() const {
  DhtOpsStats stats;
  stats.started = IsStarted();
  stats.participate = config_.participate;
  stats.found_records = found_.Size();
  size_t held_twice = 0; // found for the host and also in the store: one record to the host, as `records` lists it
  for (const std::string& peer_id : found_.PeerIds(DhtFoundRecords::kSelf)) {
    held_twice += store_.Contains(peer_id) ? 1 : 0;
  }
  stats.cached_records = store_.Size() + stats.found_records - held_twice;
  stats.routing_contacts = table_.Size();
  stats.routing_candidates = table_.CandidateCount();
  DhtServer::Stats inbound;
  {
    std::lock_guard lock(server_mu_);
    if (server_) {
      inbound = server_->InboundStats();
    }
  }
  stats.inbound_find_peer = inbound.inbound_find_peer;
  stats.inbound_store = inbound.inbound_store;
  stats.inbound_rate_limited = inbound.inbound_rate_limited;
  stats.store_rejected = inbound.store_rejected;
  stats.help = config_.help && config_.participate;
  stats.help_walks_known = inbound.help_walks_known;
  stats.help_walks_strangers = inbound.help_walks_strangers;
  stats.help_answered_held = inbound.help_answered_held;
  stats.help_deadline_answers = inbound.help_deadline_answers;
  stats.help_waited = inbound.help_waited;
  stats.help_busy = inbound.help_busy;
  stats.help_refused_helper = inbound.help_refused_helper;
  stats.help_refused_strangers = inbound.help_refused_strangers;
  stats.help_refused_network = inbound.help_refused_network;
  stats.help_refused_asker = inbound.help_refused_asker;
  stats.help_in_flight = inbound.help_in_flight;
  const DhtClient::Stats outbound = client_.OutboundStats();
  stats.find_peer_issued = outbound.find_peer_issued;
  stats.after_miss_lookups = outbound.after_miss_lookups;
  stats.after_miss_nothing_newer = outbound.after_miss_nothing_newer;
  stats.self_publishes = outbound.self_publishes;
  stats.last_publish_targets = outbound.last_publish_targets;
  stats.soft_reputation_skips = outbound.soft_reputation_skips;
  stats.asks_refused_here = outbound.asks_refused_here;
  stats.help_dials_paced = outbound.help_dials_paced;
  stats.help_walks_not_looked = outbound.help_walks_not_looked;
  stats.help_asks = outbound.help_asks;
  stats.help_asks_refused_here = outbound.help_asks_refused_here;
  stats.soft_reputation_penalized_peers = outbound.soft_reputation_penalized_peers;
  stats.records_update_needed = outbound.records_update_needed;
  stats.records_older = outbound.records_older;
  stats.publish_backoff_seconds = outbound.publish_backoff_seconds;
  stats.publish_settle_seconds = outbound.publish_settle_seconds;
  stats.lookup = outbound.lookup;
  stats.helper_order = outbound.helper_order;
  stats.helped_asks = outbound.helped_asks;
  stats.helped_lookups_out_of_time = outbound.helped_lookups_out_of_time;
  stats.helpers_held = outbound.helpers_held;
  stats.candidate_pings = outbound.candidate_pings;
  stats.candidates_admitted = outbound.candidates_admitted;
  stats.failed_ask_pings = outbound.failed_ask_pings;
  stats.reach_marks_acted_on = outbound.reach_marks_acted_on;
  stats.reach_gone_removed = outbound.reach_gone_removed;
  stats.reach_held_asked_elsewhere = outbound.reach_held_asked_elsewhere;
  stats.follow_asks = outbound.follow_asks;
  stats.follow_moved = outbound.follow_moved;
  stats.follow_dropped = outbound.follow_dropped;
  stats.follow_not_newer = outbound.follow_not_newer;
  stats.follow_not_there = outbound.follow_not_there;
  stats.reach_wired = reach_wired_.load(std::memory_order_acquire);
  return stats;
}

std::string AmpDhtProtocol::FormatOpsStatusJson() const {
  const DhtOpsStats stats = Stats();
  common::Object object;
  object.set("started", stats.started);
  object.set("participate", stats.participate);
  object.set("cached_records", static_cast<int64_t>(stats.cached_records));
  object.set("found_records", static_cast<int64_t>(stats.found_records));
  object.set("routing_contacts", static_cast<int64_t>(stats.routing_contacts));
  object.set("routing_candidates", static_cast<int64_t>(stats.routing_candidates)); // counts only, never a peer
  object.set("candidate_pings", static_cast<int64_t>(stats.candidate_pings));
  object.set("candidates_admitted", static_cast<int64_t>(stats.candidates_admitted));
  object.set("failed_ask_pings", static_cast<int64_t>(stats.failed_ask_pings));
  object.set("inbound_find_peer", static_cast<int64_t>(stats.inbound_find_peer));
  object.set("inbound_store", static_cast<int64_t>(stats.inbound_store));
  object.set("inbound_rate_limited", static_cast<int64_t>(stats.inbound_rate_limited));
  object.set("store_rejected", static_cast<int64_t>(stats.store_rejected));
  object.set("find_peer_issued", static_cast<int64_t>(stats.find_peer_issued));
  object.set("after_miss_lookups", static_cast<int64_t>(stats.after_miss_lookups));
  object.set("after_miss_nothing_newer", static_cast<int64_t>(stats.after_miss_nothing_newer));
  object.set("self_publishes", static_cast<int64_t>(stats.self_publishes));
  object.set("last_publish_targets", static_cast<int64_t>(stats.last_publish_targets));
  object.set("soft_reputation_skips", static_cast<int64_t>(stats.soft_reputation_skips));
  object.set("asks_refused_here", static_cast<int64_t>(stats.asks_refused_here));
  {
    common::Object reach; // what the DHT did with the reach record's marks (docs/DHT.md § 4.2), counts only
    reach.set("wired", stats.reach_wired);
    reach.set("marks_acted_on", static_cast<int64_t>(stats.reach_marks_acted_on));
    reach.set("gone_removed", static_cast<int64_t>(stats.reach_gone_removed));
    reach.set("held_asked_elsewhere", static_cast<int64_t>(stats.reach_held_asked_elsewhere));
    object.set("reach", std::move(reach));
  }
  {
    common::Object follow; // entries that followed their peer when it linked in (docs/DHT.md § 4.2b), counts only
    follow.set("asks", static_cast<int64_t>(stats.follow_asks));
    follow.set("moved", static_cast<int64_t>(stats.follow_moved));
    follow.set("dropped", static_cast<int64_t>(stats.follow_dropped));
    follow.set("not_newer", static_cast<int64_t>(stats.follow_not_newer));
    follow.set("not_there", static_cast<int64_t>(stats.follow_not_there));
    object.set("follow", std::move(follow));
  }
  object.set("soft_reputation_penalized_peers", static_cast<int64_t>(stats.soft_reputation_penalized_peers));
  object.set("records_update_needed", static_cast<int64_t>(stats.records_update_needed));
  object.set("records_older", static_cast<int64_t>(stats.records_older));
  object.set("publish_backoff_seconds", stats.publish_backoff_seconds);
  object.set("publish_settle_seconds", stats.publish_settle_seconds);
  object.set("lookup", DhtLookupModeName(stats.lookup)); // in force (docs/DHT.md § 8.4)
  if (stats.lookup == DhtLookupMode::Helped) {           // counts only, never a helper or a target
    common::Object helped;
    helped.set("helper_order", DhtHelperOrderName(stats.helper_order));
    helped.set("asks", static_cast<int64_t>(stats.helped_asks));
    helped.set("out_of_time", static_cast<int64_t>(stats.helped_lookups_out_of_time));
    helped.set("helpers_held", static_cast<int64_t>(stats.helpers_held));
    object.set("helped", std::move(helped));
  }
  if (stats.help) { // counts only, never an asker or a target (docs/DHT.md § 8.3)
    common::Object help;
    help.set("walks_known", static_cast<int64_t>(stats.help_walks_known));
    help.set("walks_strangers", static_cast<int64_t>(stats.help_walks_strangers));
    help.set("in_flight", static_cast<int64_t>(stats.help_in_flight));
    help.set("answered_held", static_cast<int64_t>(stats.help_answered_held));
    help.set("deadline_answers", static_cast<int64_t>(stats.help_deadline_answers));
    help.set("waited", static_cast<int64_t>(stats.help_waited));
    help.set("busy", static_cast<int64_t>(stats.help_busy));
    help.set("dials_paced", static_cast<int64_t>(stats.help_dials_paced));
    help.set("not_looked", static_cast<int64_t>(stats.help_walks_not_looked));
    help.set("asks", static_cast<int64_t>(stats.help_asks));
    help.set("asks_refused_here", static_cast<int64_t>(stats.help_asks_refused_here));
    common::Object refused;
    refused.set("helper", static_cast<int64_t>(stats.help_refused_helper));
    refused.set("strangers", static_cast<int64_t>(stats.help_refused_strangers));
    refused.set("network", static_cast<int64_t>(stats.help_refused_network));
    refused.set("asker", static_cast<int64_t>(stats.help_refused_asker));
    help.set("refused", std::move(refused));
    object.set("help", std::move(help));
  }
  std::vector<common::Value> record_rows;
  for (const PeerRoutingRecord& record : SnapshotRecords()) {
    common::Object row;
    row.set("peer_id", record.peer_id);
    row.set("seq", record.seq);
    std::vector<common::Value> addrs;
    for (const std::string& ma : record.multiaddrs) {
      addrs.emplace_back(ma);
    }
    row.set("multiaddrs", common::makeArray(std::move(addrs)));
    if (record.capabilities) {
      common::Object caps;
      caps.set("circuit_relay", record.capabilities->circuit_relay);
      caps.set("media_relay", record.capabilities->media_relay);
      row.set("capabilities", std::move(caps));
    }
    record_rows.emplace_back(std::make_shared<common::Object>(std::move(row)));
  }
  object.set("records", common::makeArray(std::move(record_rows)));
  return common::DumpJson(object);
}

} // namespace pp::mesh
