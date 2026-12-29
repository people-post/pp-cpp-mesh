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
      runtime_(runtime) {}

void AmpDhtProtocol::Configure(AmpDhtProtocolConfig config) {
  config_ = std::move(config);
  configured_ = true;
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
        [this](const std::string& peer_id, const std::string& dial_addr) { client_.NoteHeard(peer_id, dial_addr); },
        post_worker_, clocks_);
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
  auto pending = pending_.Hold(std::move(on_done), RefuseStopped);
  if (!pending) {
    return; // stopped: answered at once
  }
  auto run = [this, target_peer_id, pending]() {
    client_.FindPeer(target_peer_id, [pending](FindPeerRoe found) { (void)pending->Answer(std::move(found)); });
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
  // Each read under its own lock: the parts can change between them, so the count is held at 0.
  const size_t held = store_.Size() + stats.found_records;
  stats.cached_records = held > held_twice ? held - held_twice : 0;
  stats.routing_contacts = table_.Size();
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
  const DhtClient::Stats outbound = client_.OutboundStats();
  stats.find_peer_issued = outbound.find_peer_issued;
  stats.self_publishes = outbound.self_publishes;
  stats.last_publish_targets = outbound.last_publish_targets;
  stats.soft_reputation_skips = outbound.soft_reputation_skips;
  stats.soft_reputation_penalized_peers = outbound.soft_reputation_penalized_peers;
  stats.records_update_needed = outbound.records_update_needed;
  stats.records_older = outbound.records_older;
  stats.publish_backoff_seconds = outbound.publish_backoff_seconds;
  stats.publish_settle_seconds = outbound.publish_settle_seconds;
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
  object.set("inbound_find_peer", static_cast<int64_t>(stats.inbound_find_peer));
  object.set("inbound_store", static_cast<int64_t>(stats.inbound_store));
  object.set("inbound_rate_limited", static_cast<int64_t>(stats.inbound_rate_limited));
  object.set("store_rejected", static_cast<int64_t>(stats.store_rejected));
  object.set("find_peer_issued", static_cast<int64_t>(stats.find_peer_issued));
  object.set("self_publishes", static_cast<int64_t>(stats.self_publishes));
  object.set("last_publish_targets", static_cast<int64_t>(stats.last_publish_targets));
  object.set("soft_reputation_skips", static_cast<int64_t>(stats.soft_reputation_skips));
  object.set("soft_reputation_penalized_peers", static_cast<int64_t>(stats.soft_reputation_penalized_peers));
  object.set("records_update_needed", static_cast<int64_t>(stats.records_update_needed));
  object.set("records_older", static_cast<int64_t>(stats.records_older));
  object.set("publish_backoff_seconds", stats.publish_backoff_seconds);
  object.set("publish_settle_seconds", stats.publish_settle_seconds);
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
  // The routing table: whom this host asks and hints, and where it dials them.
  std::vector<common::Value> contact_rows;
  const int64_t now_ms = clocks_.SteadyMs();
  for (const DhtContact& contact : table_.Contacts()) {
    common::Object row;
    row.set("peer_id", contact.peer_id);
    row.set("multiaddr", contact.multiaddr);
    row.set("heard_ms_ago", now_ms - contact.last_heard_ms);
    contact_rows.emplace_back(std::make_shared<common::Object>(std::move(row)));
  }
  object.set("contacts", common::makeArray(std::move(contact_rows)));
  return common::DumpJson(object);
}

} // namespace pp::mesh
