#pragma once

#include "mesh/discovery/DirectoryTypes.h"
#include "mesh/discovery/client/DirectoryClient.h"
#include "mesh/discovery/serve/DirectoryServer.h"
#include "mesh/types/IDirectoryClient.h"
#include "amp/link/MeshRuntime.h"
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

  static Failure WrapLinkFailure(const pp::amp::PeerLinkManager::Failure& child) {
    return DirectoryClient::WrapLinkFailure(child);
  }

  AmpDirectoryProtocol(pp::amp::MeshRuntime& runtime, IoPump io_pump = {}, WorkerPost post_worker = {});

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
   * waiting for the lane's turn (pp-browser #816), and one still queued when Stop runs is dropped unanswered.
   */
  void ListMeshNodesAsync(std::function<void(ListRoe)> on_done) {
    if (runtime_.OnDriverThread()) {
      client_.ListMeshNodesAsync(std::move(on_done));
      return;
    }
    runtime_.PostToIo(pp::amp::Named("list the directory's mesh nodes",
                                     lane_calls_.Bind([this, on_done = std::move(on_done)]() mutable {
                                       client_.ListMeshNodesAsync(std::move(on_done));
                                     })));
  }

private:
  DirectoryServer server_;
  DirectoryClient client_;
  pp::amp::MeshRuntime& runtime_;
  /** ListMeshNodesAsync's posts: dropped once Stop has run. */
  pp::Lifetime lane_calls_;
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
