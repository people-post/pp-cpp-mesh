#pragma once

#include "mesh/dht/DhtClocks.h"
#include "mesh/dht/DhtRecordStore.h"
#include "mesh/dht/DhtRoutingTable.h"
#include "mesh/dht/DhtTypes.h"
#include "mesh/dht/client/DhtClient.h"
#include "mesh/dht/serve/DhtServer.h"
#include "mesh/shared/PendingDones.h"

#include "amp/link/AmpRuntime.h"
#include "amp/link/NamedTask.h"
#include "common/Lifetime.h"
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pp::mesh {

/**
 * Amp L4 mesh DHT (`/pp-mesh/dht/1.0.0`) — FIND_PEER + self STORE. Owns the record store both
 * ends share: `serve/DhtServer` answers find_peer / store from it, `client/DhtClient` looks peers
 * up (caching what it finds) and publishes the self record while participating. MeshHost owns one
 * when Amp is up. The server is built only once the host serves the DHT (SetServing; pp-specs mesh-node-boundary
 * MB006): a host that does not answers no DHT requests at all.
 */
class AmpDhtProtocol {
public:
  using Err = DhtClient::Err;
  using Failure = DhtClient::Failure;
  using FindPeerRoe = DhtClient::FindPeerRoe;
  using RpcRoe = DhtClient::RpcRoe;
  using WorkerPost = DhtServer::WorkerPost;

  /** Map immediate link-manager failure → DHT Err (never inspect ADP/PeerLink codes). */
  static Failure WrapLinkFailure(const pp::amp::LinkFailure& child) { return DhtClient::WrapLinkFailure(child); }

  /**
   * `clocks`: the DHT's two times (CS028), handed to its store, client and server; none: the system's. It hears the
   * runtime's link events from now until it goes (DhtClient::OnLinkEvent).
   */
  AmpDhtProtocol(pp::amp::AmpRuntime& runtime, WorkerPost post_worker = {}, DhtClocks clocks = {});
  /** Stops hearing the runtime's link events; the runtime outlives it, its lane not running then (MeshHost's order). */
  ~AmpDhtProtocol();

  AmpDhtProtocol(const AmpDhtProtocol&) = delete;
  AmpDhtProtocol& operator=(const AmpDhtProtocol&) = delete;

  void Configure(AmpDhtProtocolConfig config);
  /**
   * Sign the self record with `sign` (the host's device signer) and publish `public_key` with it, in place of the
   * config's device_signing_secret and device_signing_public (DhtClient::SetDeviceSigner). Before Start.
   */
  void SetDeviceSigner(MeshDeviceSigner sign, std::vector<uint8_t> public_key) {
    client_.SetDeviceSigner(std::move(sign), std::move(public_key));
  }
  void Start();
  void Stop();
  bool IsStarted() const { return client_.IsStarted(); }
  /**
   * Whether this host serves the DHT (answers find_peer and store); a participant (Configure's `participate`) serves
   * whatever this says. Serving builds the server (started with the protocol); not serving keeps one built, answering
   * as `participate` says. Io lane, as Configure.
   */
  void SetServing(bool serve);
  /** A server is built and this host serves the DHT. Any thread. */
  bool IsServing() const { return serving_.load(std::memory_order_acquire); }

  /** Periodic, on the io lane: publish the self record when due, refresh stale buckets, ping the routing table's
   * candidates (docs/DHT.md § 4.2a), and drop contacts the reach record says are gone. */
  void Tick() {
    client_.PublishSelfIfDue();
    client_.RefreshIfDue();
    client_.PingCandidatesIfDue();
    client_.SweepIfDue();
  }
  /**
   * How soon Tick has something to look at again: its gate check (every second) while it takes part or sweeps held-
   * down contacts; never while stopped or doing neither (AmpRuntime::kIoTickIdle). Io lane.
   */
  std::chrono::milliseconds TickInterval() const {
    if (!client_.IsStarted() || (!config_.participate && !config_.reach_held_down && !config_.reach_gone)) {
      return pp::amp::AmpRuntime::kIoTickIdle;
    }
    return std::chrono::milliseconds(DhtClient::kGateCheckMs);
  }

  /**
   * Any thread. The lookup runs on the io lane, where the DHT's state is: off it, it is posted, never waiting for the
   * lane's turn. `on_done` once (v11.4.1: never dropped): where the lookup finishes; NotStarted at
   * once on the caller while stopped; NotStarted at Stop, on the thread that stops, for a lookup still queued or in
   * flight then.
   */
  void FindPeer(const std::string& target_peer_id, std::function<void(FindPeerRoe)> on_done);
  /**
   * As FindPeer, for a lookup after a dial to what this host holds for the peer failed (docs/DHT.md § 4.4): the held
   * record does not answer it; a newer one does, else the held one with `nothing_newer` (DhtClient::FindPeerAfterMiss).
   */
  void FindPeerAfterMiss(const std::string& target_peer_id, std::function<void(FindPeerRoe)> on_done);

  /**
   * How FindPeer looks up now, and which helper a helped lookup asks first (docs/DHT.md § 8.4): what is in force, which
   * may differ from what Configure asked (`Walk` without `participate`, `ByTarget` with a short secret). Any thread.
   */
  DhtLookupMode Lookup() const { return client_.Lookup(); }
  DhtHelperOrder HelperOrder() const { return client_.HelperOrder(); }

  /** Drop routing contacts the reach record says are gone now (Tick does it every 30 s; DhtClient::SweepHeldDown). */
  void SweepHeldDown() { client_.SweepHeldDown(); }
  /** The peer's row changed what it offers: a "serves no DHT" hold on it ends (DhtClient::ForgetNotServed). */
  void ForgetNotServed(const std::string& peer_id) { client_.ForgetNotServed(peer_id); }

  /** A record held for this host's use, STOREd here (or its own) or found by its own lookups: DhtClient::Held. */
  std::optional<PeerRoutingRecord> LocalRecord(const std::string& peer_id) const { return client_.Held(peer_id); }
  /**
   * Every way `record` names is held down here by the reach record (DhtClient::NoWayHere). On the io lane: it reads the
   * client's config, which Configure sets there.
   */
  bool NoWayHere(const PeerRoutingRecord& record) const { return client_.NoWayHere(record); }
  /** As above, or tried here by the reach that just missed (DhtClient::NoWayHere with `tried`). On the io lane. */
  bool NoWayHere(const PeerRoutingRecord& record, const DhtTriedHere& tried) const {
    return client_.NoWayHere(record, tried);
  }
  const DhtRoutingTable& RoutingTable() const { return table_; }
  /** The records LocalRecord answers, one per peer_id. */
  std::vector<PeerRoutingRecord> SnapshotRecords() const;
  DhtOpsStats Stats() const;
  std::string FormatOpsStatusJson() const;

private:
  /** FindPeer and FindPeerAfterMiss: held for Stop, run on the io lane. */
  void FindPeerOnLane(const std::string& target_peer_id, bool after_miss, std::function<void(FindPeerRoe)> on_done);
  DhtClocks clocks_;
  DhtRecordStore store_;
  DhtFoundRecords found_;
  DhtRoutingTable table_;
  AmpDhtProtocolConfig config_;
  bool configured_ = false;
  bool serve_asked_ = false;
  void ApplyServing();
  DhtClient client_;
  WorkerPost post_worker_;
  /** Built by SetServing (io lane); Stats reads it from any thread, under server_mu_. */
  std::unique_ptr<DhtServer> server_;
  mutable std::mutex server_mu_;
  std::atomic<bool> serving_{false};
  /** The configuration's `reach_held_down` is set (Configure, io lane); Stats reads it from any thread. */
  std::atomic<bool> reach_wired_{false};
  pp::amp::AmpRuntime& runtime_;
  /** Its link-event listener on the runtime (DhtClient::OnLinkEvent). */
  pp::amp::LinkEventListenerId link_events_{};
  /** FindPeer's posts: dropped once Stop has run (their lookups answered there). */
  pp::Lifetime lane_calls_;
  /** FindPeer's lookups not answered yet: Stop answers them. */
  PendingDones<std::function<void(FindPeerRoe)>> pending_;
};

} // namespace pp::mesh
