#pragma once

#include "mesh/discovery/DirectoryTypes.h"
#include "mesh/discovery/client/DirectoryClient.h"
#include "mesh/discovery/serve/DirectoryServer.h"
#include "mesh/shared/PendingDones.h"
#include "mesh/types/IDirectoryClient.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/NamedTask.h"
#include "common/Lifetime.h"
#include <functional>
#include <string>
#include <vector>

namespace pp::mesh {

/**
 * Amp L4 directory twin (`/pp-mesh/directory/1.0.0`) — list_mesh_nodes. One config drives both
 * ends: `serve/DirectoryServer` answers from an injected snapshot, `client/DirectoryClient` fans
 * out to query_peer_keys. MeshHost owns one when Amp is up.
 */
class AmpDirectoryProtocol {
public:
  using Err = DirectoryClient::Err;
  using Failure = DirectoryClient::Failure;
  using ListRoe = DirectoryClient::ListRoe;
  using IoPump = DirectoryClient::IoPump;
  using WorkerPost = DirectoryServer::WorkerPost;

  static Failure WrapLinkFailure(const pp::amp::LinkFailure& child) { return DirectoryClient::WrapLinkFailure(child); }

  AmpDirectoryProtocol(pp::amp::AmpRuntime& runtime, IoPump io_pump = {}, WorkerPost post_worker = {});

  AmpDirectoryProtocol(const AmpDirectoryProtocol&) = delete;
  AmpDirectoryProtocol& operator=(const AmpDirectoryProtocol&) = delete;

  void Configure(AmpDirectoryProtocolConfig config);
  void SetNodesProvider(AmpDirectoryNodesProvider provider) { server_.SetNodesProvider(std::move(provider)); }
  void SetNodesSnapshot(std::vector<MeshNodeHit> nodes) { server_.SetNodesSnapshot(std::move(nodes)); }

  void Start();
  void Stop();
  bool IsStarted() const { return server_.IsStarted(); }

  /** Blocking list against configured query_peer_keys (first success wins). */
  ListRoe ListMeshNodes() { return client_.ListMeshNodes(); }
  /**
   * Any thread. The request runs on the io lane, where the link calls it makes belong: off it, it is posted, never
   * waiting for the lane's turn (pp-browser #816). `on_done` once (v11.4.1: never dropped): where the request finishes
   * (the io lane); NotStarted at once on the caller while stopped; NotStarted at Stop, on the thread that stops, for a
   * request still queued or in flight then.
   */
  void ListMeshNodesAsync(std::function<void(ListRoe)> on_done);

private:
  DirectoryServer server_;
  DirectoryClient client_;
  pp::amp::AmpRuntime& runtime_;
  /** ListMeshNodesAsync's posts: dropped once Stop has run (their requests answered there). */
  pp::Lifetime lane_calls_;
  /** ListMeshNodesAsync's requests not answered yet: Stop answers them. */
  PendingDones<std::function<void(ListRoe)>> pending_;
};

/**
 * IDirectoryClient adapter over AmpDirectoryProtocol (N029 nd4).
 * Person lookups fail, so a client that fails over (the app's) falls through to its next backend.
 */
class AmpDirectoryClient : public IDirectoryClient {
public:
  explicit AmpDirectoryClient(AmpDirectoryProtocol& service);

  Roe<std::vector<DirectoryHit>> SearchPeople(const std::string& query) override;
  Roe<DirectoryHit> LookupByAccount(const std::string& account_id) override;
  Roe<std::vector<MeshNodeHit>> ListMeshNodes() override;

private:
  AmpDirectoryProtocol& service_;
};

} // namespace pp::mesh
