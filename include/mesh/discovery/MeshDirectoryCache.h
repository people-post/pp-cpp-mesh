#pragma once

#include "mesh/types/MeshConfigTypes.h"
#include "mesh/types/DirectoryTypes.h"
#include "common/Error.h"
#include "common/Executor.h"
#include "common/Lifetime.h"

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>
namespace pp::mesh {

/**
 * Periodic cache of the relay's directory listings (mesh_node). Fetcher is injected so base/mesh stays free of HTTP
 * client wiring.
 *
 * A refresh runs on `blocking` (the sync fetcher waits on HTTP; persisting writes a file) and lands
 * there: `on_updated` runs on that thread — the app moves its own work to its thread (docs/THREADING.md
 * § Mesh threads, rule 2). Destruction drops a refresh still in flight.
 */
class MeshDirectoryCache {
public:
  using Fetcher = std::function<Roe<std::vector<MeshDirectoryNode>>()>;
  /** Completion may run on any thread; the result is applied on `blocking`. */
  using AsyncFetcher = std::function<void(std::function<void(Roe<std::vector<MeshDirectoryNode>>)>)>;

  /** `blocking`: the mesh's executor for long waits (null: inline, tests). */
  MeshDirectoryCache(Fetcher fetcher, std::shared_ptr<pp::Executor> blocking);
  /** Waits for a result being applied on another thread; a fetch in progress is dropped when done. */
  ~MeshDirectoryCache();
  MeshDirectoryCache(const MeshDirectoryCache&) = delete;
  MeshDirectoryCache& operator=(const MeshDirectoryCache&) = delete;

  void SetRefreshInterval(std::chrono::seconds interval);
  void SetFailureBackoff(std::chrono::seconds backoff);
  void SetOnUpdated(std::function<void()> callback);
  /** When set, RequestRefresh prefers this over parking a worker on sync Fetcher. */
  void SetAsyncFetcher(AsyncFetcher fetcher);
  /**
   * Machine-wide last-good mesh_node list (a cold start before HTTP answers). Call LoadPersisted() after set so
   * Snapshot is non-empty before first refresh.
   */
  void SetPersistPath(std::string path);
  /**
   * Where the list comes from (the directory's address, as the app names it; "" none). The saved list is written with
   * it (`source`), and a saved list of another source is not loaded: a list one directory gave is never taken for
   * another's. A file without one (saved before 10.2.0) is loaded as before. Call before LoadPersisted().
   */
  void SetSource(std::string source);
  void LoadPersisted();

  /** Thread-safe snapshot for hop policy (may be empty before first refresh / load). */
  std::vector<MeshDirectoryNode> Snapshot() const;

  /** Cheap due-check; schedules a refresh when the interval elapsed. */
  void MaybeRefresh();

  /** Force a refresh (no-op while in flight). */
  void RequestRefresh();

private:
  void ApplyRefreshResult(Roe<std::vector<MeshDirectoryNode>> result);
  void PersistLocked() const;

  Fetcher fetcher_;
  AsyncFetcher async_fetcher_;
  mutable std::mutex mutex_;
  std::vector<MeshDirectoryNode> nodes_;
  std::string persist_path_;
  std::string source_;
  std::chrono::steady_clock::time_point next_refresh_at_{};
  std::chrono::seconds refresh_interval_{300};
  std::chrono::seconds failure_backoff_{60};
  bool inflight_ = false;
  std::function<void()> on_updated_;
  const std::shared_ptr<pp::Executor> blocking_;
  /** Last: invalidated first, before the fields a late result would touch. */
  pp::Lifetime lifetime_;
};

/**
 * Claims only exclude: drop the nodes that say they speak another amp wire version. A node that says
 * nothing (amp_wire 0: before nodes said it) stays and is dialed as before; a claim never ranks a node higher.
 */
std::vector<MeshDirectoryNode> WithoutOtherWireVersions(std::vector<MeshDirectoryNode> nodes);

/**
 * The directory's mesh_node hits as per-device rows for hop policy: one row per endpoint with a PeerId, carrying the
 * node's capabilities, claims and name fields (an empty entity_kind reads as mesh_node). A hit with no endpoint gives
 * no row. Since v16.0.0 the conversion is direct; the name directory (NameRecord) it went through is gone.
 */
std::vector<MeshDirectoryNode> MeshDirectoryNodesFromHits(const std::vector<MeshNodeHit>& hits);

} // namespace pp::mesh
