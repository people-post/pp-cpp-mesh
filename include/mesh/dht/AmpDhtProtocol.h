#pragma once

#include "mesh/dht/DhtRecordStore.h"
#include "mesh/dht/DhtRoutingTable.h"
#include "mesh/dht/DhtTypes.h"
#include "mesh/dht/client/DhtClient.h"
#include "mesh/dht/serve/DhtServer.h"

#include "amp/link/MeshRuntime.h"
#include "amp/link/NamedTask.h"
#include "common/Lifetime.h"
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {

/**
 * Amp L4 mesh DHT (`/pp-mesh/dht/1.0.0`) — FIND_PEER + self STORE. Owns the record store both
 * ends share: `serve/DhtServer` answers find_peer / store from it, `client/DhtClient` looks peers
 * up (caching what it finds) and publishes the self record while participating. MeshHost owns one
 * when Amp is up.
 */
class AmpDhtProtocol {
public:
  using Err = DhtClient::Err;
  using Failure = DhtClient::Failure;
  using FindPeerRoe = DhtClient::FindPeerRoe;
  using RpcRoe = DhtClient::RpcRoe;
  using WorkerPost = DhtServer::WorkerPost;

  /** Map immediate link-manager failure → DHT Err (never inspect ADP/PeerLink codes). */
  static Failure WrapLinkFailure(const pp::amp::PeerLinkManager::Failure& child) {
    return DhtClient::WrapLinkFailure(child);
  }

  AmpDhtProtocol(pp::amp::MeshRuntime& runtime, WorkerPost post_worker = {});

  AmpDhtProtocol(const AmpDhtProtocol&) = delete;
  AmpDhtProtocol& operator=(const AmpDhtProtocol&) = delete;

  void Configure(AmpDhtProtocolConfig config);
  void Start();
  void Stop();
  bool IsStarted() const { return client_.IsStarted(); }

  /** Periodic, on the io lane: publish the self record when due, refresh stale buckets, and drop
   * contacts the reach record holds down. */
  void Tick() {
    client_.PublishSelfIfDue();
    client_.RefreshIfDue();
    client_.SweepIfDue();
  }
  /**
   * How soon Tick has something to look at again: its gate check (every second) while it takes part or sweeps held-
   * down contacts; never while stopped or doing neither (MeshRuntime::kIoTickIdle). Io lane.
   */
  std::chrono::milliseconds TickInterval() const {
    if (!client_.IsStarted() || (!config_.participate && !config_.reach_held_down)) {
      return pp::amp::MeshRuntime::kIoTickIdle;
    }
    return std::chrono::milliseconds(DhtClient::kGateCheckMs);
  }

  /**
   * Any thread. The lookup runs on the io lane, where the DHT's state is: off it, it is posted, never waiting for the
   * lane's turn (pp-browser #816), and one still queued when Stop runs is dropped unanswered. `on_done` runs where the
   * lookup finishes.
   */
  void FindPeer(const std::string& target_peer_id, std::function<void(FindPeerRoe)> on_done) {
    if (runtime_.OnDriverThread()) {
      client_.FindPeer(target_peer_id, std::move(on_done));
      return;
    }
    runtime_.PostToIo(pp::amp::Named("find a peer in the DHT",
                                     lane_calls_.Bind([this, target_peer_id, on_done = std::move(on_done)]() mutable {
                                       client_.FindPeer(target_peer_id, std::move(on_done));
                                     })));
  }

  /** Drop routing contacts the reach record holds down now (Tick does it every 30 s). */
  void SweepHeldDown() { client_.SweepHeldDown(); }

  std::optional<PeerRoutingRecord> LocalRecord(const std::string& peer_id) const { return store_.Get(peer_id); }
  const DhtRoutingTable& RoutingTable() const { return table_; }
  std::vector<PeerRoutingRecord> SnapshotRecords() const { return store_.Snapshot(); }
  DhtOpsStats Stats() const;
  std::string FormatOpsStatusJson() const;

private:
  DhtRecordStore store_;
  DhtRoutingTable table_;
  AmpDhtProtocolConfig config_;
  DhtServer server_;
  DhtClient client_;
  pp::amp::MeshRuntime& runtime_;
  /** FindPeer's posts: dropped once Stop has run. */
  pp::Lifetime lane_calls_;
};

} // namespace pp::mesh
