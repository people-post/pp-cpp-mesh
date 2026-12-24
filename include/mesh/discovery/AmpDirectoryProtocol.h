#pragma once

#include "mesh/discovery/DirectoryTypes.h"
#include "mesh/discovery/client/DirectoryClient.h"
#include "mesh/discovery/serve/DirectoryServer.h"
#include "mesh/shared/PendingDones.h"
#include "mesh/types/IDirectoryClient.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/NamedTask.h"
#include "common/Lifetime.h"
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {

/**
 * Amp L4 directory twin (`/pp-mesh/directory/1.0.0`) — list_mesh_nodes. One config drives both
 * ends: `serve/DirectoryServer` answers from an injected snapshot, `client/DirectoryClient` fans
 * out to query_peer_keys. MeshHost owns one when Amp is up. The server is built only once the host serves the
 * directory (SetServing; pp-specs mesh-node-boundary MB006): a host that does not answers no list requests at all.
 */
class AmpDirectoryProtocol {
public:
  using Err = DirectoryClient::Err;
  using Failure = DirectoryClient::Failure;
  using ListRoe = DirectoryClient::ListRoe;
  using WorkerPost = DirectoryServer::WorkerPost;

  static Failure WrapLinkFailure(const pp::amp::LinkFailure& child) { return DirectoryClient::WrapLinkFailure(child); }

  explicit AmpDirectoryProtocol(pp::amp::AmpRuntime& runtime, WorkerPost post_worker = {});

  AmpDirectoryProtocol(const AmpDirectoryProtocol&) = delete;
  AmpDirectoryProtocol& operator=(const AmpDirectoryProtocol&) = delete;

  void Configure(AmpDirectoryProtocolConfig config);
  /** What the server lists: kept, and handed to a server built later (SetServing). Any thread. */
  void SetNodesProvider(AmpDirectoryNodesProvider provider);
  void SetNodesSnapshot(std::vector<MeshNodeHit> nodes);

  void Start();
  void Stop();
  bool IsStarted() const { return client_.IsStarted(); }
  /**
   * Whether this host serves the directory. The first `true` builds the server (started with the protocol); `false`
   * keeps one built. The thread that starts and stops it.
   */
  void SetServing(bool serve);
  /** A server is built and this host serves the directory. Any thread. */
  bool IsServing() const { return serving_.load(std::memory_order_acquire); }

  /** Blocking list against configured query_peer_keys (first success wins). */
  ListRoe ListMeshNodes() { return client_.ListMeshNodes(); }
  /**
   * Any thread. The request runs on the io lane, where the link calls it makes belong: off it, it is posted, never
   * waiting for the lane's turn. `on_done` once (v11.4.1: never dropped): where the request finishes
   * (the io lane); NotStarted at once on the caller while stopped; NotStarted at Stop, on the thread that stops, for a
   * request still queued or in flight then.
   */
  void ListMeshNodesAsync(std::function<void(ListRoe)> on_done);

private:
  DirectoryServer* Server() const;

  DirectoryClient client_;
  pp::amp::AmpRuntime& runtime_;
  WorkerPost post_worker_;
  AmpDirectoryProtocolConfig config_;
  bool configured_ = false;
  /** Built by SetServing; it and what it lists are under mu_ (set from any thread). */
  mutable std::mutex mu_;
  std::unique_ptr<DirectoryServer> server_;
  AmpDirectoryNodesProvider provider_;
  std::optional<std::vector<MeshNodeHit>> snapshot_;
  std::atomic<bool> serving_{false};
  /** ListMeshNodesAsync's posts: dropped once Stop has run (their requests answered there). */
  pp::Lifetime lane_calls_;
  /** ListMeshNodesAsync's requests not answered yet: Stop answers them. */
  PendingDones<std::function<void(ListRoe)>> pending_;
};

/**
 * IDirectoryClient adapter over AmpDirectoryProtocol (the directory's Amp twin). Person lookups fail, so a client that
 * fails over falls through to its next backend.
 */
class AmpDirectoryClient : public IDirectoryClient {
public:
  explicit AmpDirectoryClient(AmpDirectoryProtocol& service);

  /**
   * Both refuse: the Amp directory lists mesh nodes only. Deprecated since v15.2.0, removed at v16.0.0, when
   * pp-cpp-mesh-types 3.0.0's IDirectoryClient keeps the node list alone (pp-specs DG008).
   */
  Roe<std::vector<DirectoryHit>> SearchPeople(const std::string& query) override;
  Roe<DirectoryHit> LookupByAccount(const std::string& account_id) override;
  Roe<std::vector<MeshNodeHit>> ListMeshNodes() override;

private:
  AmpDirectoryProtocol& service_;
};

} // namespace pp::mesh
