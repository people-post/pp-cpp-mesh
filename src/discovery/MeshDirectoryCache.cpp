#include "mesh/discovery/MeshDirectoryCache.h"

#include "mesh/types/RelayNames.h"

#include "amp/L1/Types.h"

#include "common/AtomicFileWrite.h"
#include "mesh/types/MeshExecutors.h"
#include "common/ValueJson.h"

#include <fstream>
#include <memory>
#include <optional>
namespace pp::mesh {
namespace {

/**
 * The persisted file's shape version. 2 since the release-1 cutover (pp-cpp-mesh 10.0.0): the rows carry no keys, so
 * their shape did not change, but a list saved before the cutover names nodes that speak the old signed formats — a
 * file of another version is ignored (a clean start) and rewritten at the next good refresh.
 */
constexpr int kMeshDirectoryCacheSchemaVersion = 2;

common::Object NodeToObject(const MeshDirectoryNode& node) {
  common::Object o;
  o.set("peer_id", node.peer_id);
  o.set("account_id", node.account_id);
  o.set("nickname", node.nickname);
  o.set("entity_kind", node.entity_kind.empty() ? "mesh_node" : node.entity_kind);
  o.set("seq", node.seq);
  o.set("expires_at", node.expires_at);
  o.set("circuit_relay", node.circuit_relay);
  o.set("media_relay", node.media_relay);
  o.set("dht", node.dht);
  o.set("ledger_gateway", node.ledger_gateway);
  std::vector<common::Value> mas;
  mas.reserve(node.multiaddrs.size());
  for (const std::string& ma : node.multiaddrs) {
    mas.emplace_back(ma);
  }
  o.set("multiaddrs", common::makeArray(std::move(mas)));
  if (!node.relays.empty()) {
    std::vector<common::Value> relays(node.relays.begin(), node.relays.end());
    o.set("relays", common::makeArray(std::move(relays)));
  }
  if (node.amp_wire > 0) {
    o.set("amp_wire", static_cast<int64_t>(node.amp_wire));
  }
  if (!node.node_version.empty()) {
    o.set("node_version", node.node_version);
  }
  if (!node.features.empty()) {
    std::vector<common::Value> features;
    for (const std::string& f : node.features) {
      features.emplace_back(f);
    }
    o.set("features", common::makeArray(std::move(features)));
  }
  return o;
}

std::optional<MeshDirectoryNode> NodeFromObject(const common::Object& o) {
  MeshDirectoryNode node;
  node.peer_id = o.getString("peer_id").value_or("");
  if (node.peer_id.empty()) {
    return std::nullopt;
  }
  node.account_id = o.getString("account_id").value_or("");
  node.nickname = o.getString("nickname").value_or("");
  node.entity_kind = o.getString("entity_kind").value_or("mesh_node");
  node.seq = o.getIf<int64_t>("seq").value_or(0);
  node.expires_at = o.getString("expires_at").value_or("");
  node.circuit_relay = o.getIf<bool>("circuit_relay").value_or(false);
  node.media_relay = o.getIf<bool>("media_relay").value_or(false);
  node.dht = o.getIf<bool>("dht").value_or(false);
  node.ledger_gateway = o.getIf<bool>("ledger_gateway").value_or(false);
  node.amp_wire = static_cast<int>(o.getIf<int64_t>("amp_wire").value_or(0));
  node.node_version = o.getString("node_version").value_or("");
  if (const common::Array* features = o.getArray("features")) {
    for (const common::Value& v : features->elements) {
      if (auto s = common::asString(v)) {
        node.features.push_back(*s);
      }
    }
  }
  if (const common::Array* mas = o.getArray("multiaddrs")) {
    for (const common::Value& v : mas->elements) {
      if (auto s = common::asString(v)) {
        if (!s->empty()) {
          node.multiaddrs.push_back(*s);
        }
      }
    }
  }
  if (const common::Array* relays = o.getArray("relays")) {
    for (const common::Value& v : relays->elements) {
      if (auto s = common::asString(v)) {
        node.relays.push_back(*s);
      }
    }
    node.relays = NamedRelays(node.relays, node.peer_id);
  }
  return node;
}

} // namespace

std::vector<MeshDirectoryNode> WithoutOtherWireVersions(std::vector<MeshDirectoryNode> nodes) {
  std::erase_if(
      nodes, [](const MeshDirectoryNode& node) { return node.amp_wire > 0 && node.amp_wire != pp::adp::kWireVersion; });
  return nodes;
}

MeshDirectoryCache::MeshDirectoryCache(Fetcher fetcher, std::shared_ptr<pp::Executor> blocking)
    : fetcher_(std::move(fetcher)), blocking_(std::move(blocking)) {}

MeshDirectoryCache::~MeshDirectoryCache() {
  lifetime_.InvalidateAndWait();
}

void MeshDirectoryCache::SetRefreshInterval(std::chrono::seconds interval) {
  std::lock_guard lock(mutex_);
  refresh_interval_ = interval;
}

void MeshDirectoryCache::SetFailureBackoff(std::chrono::seconds backoff) {
  std::lock_guard lock(mutex_);
  failure_backoff_ = backoff;
}

void MeshDirectoryCache::SetOnUpdated(std::function<void()> callback) {
  std::lock_guard lock(mutex_);
  on_updated_ = std::move(callback);
}

void MeshDirectoryCache::SetAsyncFetcher(AsyncFetcher fetcher) {
  std::lock_guard lock(mutex_);
  async_fetcher_ = std::move(fetcher);
}

void MeshDirectoryCache::SetPersistPath(std::string path) {
  std::lock_guard lock(mutex_);
  persist_path_ = std::move(path);
}

void MeshDirectoryCache::SetSource(std::string source) {
  std::lock_guard lock(mutex_);
  source_ = std::move(source);
}

void MeshDirectoryCache::LoadPersisted() {
  std::string path;
  std::string source;
  {
    std::lock_guard lock(mutex_);
    if (persist_path_.empty() || !nodes_.empty()) {
      return;
    }
    path = persist_path_;
    source = source_;
  }
  std::ifstream in(path);
  if (!in) {
    return;
  }
  const std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  auto root = common::TryParseObject(body);
  if (!root) {
    return;
  }
  const int version = static_cast<int>(root->getIf<int64_t>("schema_version").value_or(0));
  if (version != kMeshDirectoryCacheSchemaVersion) {
    return;
  }
  // Another directory's list (an optional key: a file without it, saved before 10.2.0, is read as before).
  if (const auto saved = root->getString("source"); saved && !source.empty() && *saved != source) {
    return;
  }
  const common::Array* arr = root->getArray("nodes");
  if (!arr) {
    return;
  }
  std::vector<MeshDirectoryNode> loaded;
  loaded.reserve(arr->elements.size());
  for (const common::Value& v : arr->elements) {
    const common::Object* o = common::asObject(v);
    if (!o) {
      continue;
    }
    if (auto node = NodeFromObject(*o)) {
      loaded.push_back(std::move(*node));
    }
  }
  loaded = WithoutOtherWireVersions(std::move(loaded));
  if (loaded.empty()) {
    return;
  }
  std::function<void()> notify;
  {
    std::lock_guard lock(mutex_);
    if (!nodes_.empty()) {
      return;
    }
    nodes_ = std::move(loaded);
    notify = on_updated_;
  }
  if (notify) {
    notify();
  }
}

std::vector<MeshDirectoryNode> MeshDirectoryCache::Snapshot() const {
  std::lock_guard lock(mutex_);
  return nodes_;
}

void MeshDirectoryCache::MaybeRefresh() {
  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard lock(mutex_);
    if (inflight_ || now < next_refresh_at_) {
      return;
    }
  }
  RequestRefresh();
}

void MeshDirectoryCache::PersistLocked() const {
  if (persist_path_.empty() || nodes_.empty()) {
    return;
  }
  common::Object root;
  root.set("schema_version", int64_t{kMeshDirectoryCacheSchemaVersion});
  if (!source_.empty()) {
    root.set("source", source_);
  }
  std::vector<common::Value> rows;
  rows.reserve(nodes_.size());
  for (const MeshDirectoryNode& node : nodes_) {
    rows.emplace_back(std::make_shared<common::Object>(NodeToObject(node)));
  }
  root.set("nodes", common::makeArray(std::move(rows)));
  (void)AtomicFileWrite::Write(persist_path_, common::DumpJson(root, 2));
}

void MeshDirectoryCache::ApplyRefreshResult(Roe<std::vector<MeshDirectoryNode>> result) {
  std::function<void()> notify;
  {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(mutex_);
    inflight_ = false;
    if (result) {
      nodes_ = WithoutOtherWireVersions(std::move(*result));
      next_refresh_at_ = now + refresh_interval_;
      PersistLocked();
    } else {
      next_refresh_at_ = now + failure_backoff_;
    }
    notify = on_updated_;
  }
  if (notify) {
    notify();
  }
}

void MeshDirectoryCache::RequestRefresh() {
  AsyncFetcher async;
  Fetcher sync;
  {
    std::lock_guard lock(mutex_);
    if (inflight_) {
      return;
    }
    if (!async_fetcher_ && !fetcher_) {
      return;
    }
    inflight_ = true;
    async = async_fetcher_;
    sync = fetcher_;
  }

  auto apply =
      lifetime_.Bind([this](Roe<std::vector<MeshDirectoryNode>> result) { ApplyRefreshResult(std::move(result)); });
  if (async) {
    // The completion may arrive on the mesh's I/O lane: applying persists to disk, so not there.
    async([blocking = blocking_, apply](Roe<std::vector<MeshDirectoryNode>> result) {
      PostOrRun(blocking, [apply, result = std::move(result)]() mutable { apply(std::move(result)); });
    });
    return;
  }
  // The fetch itself is not bound: destruction never waits on HTTP; only its result is dropped.
  PostOrRun(blocking_, [sync, apply]() { apply(sync()); });
}

std::vector<MeshDirectoryNode> MeshDirectoryNodesFromHits(const std::vector<MeshNodeHit>& hits) {
  std::vector<MeshDirectoryNode> out;
  for (const MeshNodeHit& hit : hits) {
    for (const DirectoryEndpoint& ep : hit.endpoints) {
      if (ep.peer_id.empty()) {
        continue;
      }
      MeshDirectoryNode node;
      node.peer_id = ep.peer_id;
      node.multiaddrs = ep.multiaddrs;
      node.relays = ep.relays;
      node.circuit_relay = hit.capabilities.circuit_relay;
      node.media_relay = hit.capabilities.media_relay;
      node.dht = hit.capabilities.dht;
      node.ledger_gateway = hit.capabilities.ledger_gateway;
      node.account_id = hit.account_id;
      node.entity_kind = hit.entity_kind.empty() ? "mesh_node" : hit.entity_kind;
      node.seq = hit.seq;
      node.expires_at = hit.expires_at;
      node.nickname = hit.nickname.value_or("");
      node.amp_wire = hit.amp_wire;
      node.node_version = hit.node_version;
      node.features = hit.features;
      out.push_back(std::move(node));
    }
  }
  return out;
}

} // namespace pp::mesh
