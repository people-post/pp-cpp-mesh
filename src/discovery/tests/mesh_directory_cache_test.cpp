#include "mesh/discovery/MeshDirectoryCache.h"
#include "amp/L1/Types.h"
#include "mesh/discovery/NameDirectory.h"

#include "mesh/types/DirectoryTypes.h"
#include "common/ValueJson.h"
#include "common/AtomicFileWrite.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <functional>
#include <memory>
#include <vector>
namespace pp::mesh {
namespace {

class FakeDirectoryClient : public IDirectoryClient {
public:
  Roe<std::vector<DirectoryHit>> SearchPeople(const std::string& /*query*/) override {
    return std::vector<DirectoryHit>{};
  }
  Roe<DirectoryHit> LookupByAccount(const std::string& account_id) override {
    if (!person.account_id || *person.account_id != account_id) {
      return Error("not found");
    }
    return person;
  }
  Roe<std::vector<MeshNodeHit>> ListMeshNodes() override { return mesh_nodes; }

  DirectoryHit person;
  std::vector<MeshNodeHit> mesh_nodes;
};

TEST(MeshDirectoryCacheTest, NodesFromHitsPreservesNameFields) {
  MeshNodeHit hit;
  hit.account_id = "account:org";
  hit.nickname = "Org Node";
  hit.entity_kind = "mesh_node";
  hit.seq = 7;
  hit.expires_at = "2099-01-01T00:00:00Z";
  hit.capabilities.media_relay = true;
  hit.capabilities.circuit_relay = true;
  hit.capabilities.dht = true;
  hit.capabilities.ledger_gateway = true;
  DirectoryEndpoint ep;
  ep.peer_id = "12D3KooWNode";
  ep.multiaddrs = {"/ip4/9.9.9.9/udp/443/adp/2/p2p/12D3KooWNode"};
  hit.endpoints.push_back(ep);

  const auto nodes = MeshDirectoryNodesFromHits({hit});
  ASSERT_EQ(nodes.size(), 1u);
  EXPECT_EQ(nodes[0].peer_id, "12D3KooWNode");
  EXPECT_EQ(nodes[0].account_id, "account:org");
  EXPECT_EQ(nodes[0].nickname, "Org Node");
  EXPECT_EQ(nodes[0].entity_kind, "mesh_node");
  EXPECT_EQ(nodes[0].seq, 7);
  EXPECT_EQ(nodes[0].expires_at, "2099-01-01T00:00:00Z");
  EXPECT_TRUE(nodes[0].media_relay);
  EXPECT_TRUE(nodes[0].circuit_relay);
  EXPECT_TRUE(nodes[0].dht);
  EXPECT_TRUE(nodes[0].ledger_gateway);
  ASSERT_EQ(nodes[0].multiaddrs.size(), 1u);
}

/** Holds what is posted until the test runs it: the cache's `blocking` executor. */
class QueueExecutor final : public pp::Executor {
public:
  void Post(Task task) override { tasks_.push_back(std::move(task)); }
  size_t RunAll() {
    size_t ran = 0;
    while (!tasks_.empty()) {
      Task task = std::move(tasks_.front());
      tasks_.erase(tasks_.begin());
      task();
      ++ran;
    }
    return ran;
  }

private:
  std::vector<Task> tasks_;
};

Roe<std::vector<MeshDirectoryNode>> OneNode() {
  MeshDirectoryNode node;
  node.peer_id = "12D3KooWNode";
  return std::vector<MeshDirectoryNode>{node};
}

TEST(MeshDirectoryCacheTest, SnapshotEmptyBeforeRefresh) {
  MeshDirectoryCache cache(OneNode, nullptr);
  EXPECT_TRUE(cache.Snapshot().empty());
}

// docs/THREADING.md: the fetch (HTTP) runs on the mesh's `blocking` executor and the
// result lands there, `on_updated` included — no UI delivery in the mesh.
TEST(MeshDirectoryCacheTest, RefreshRunsAndLandsOnTheBlockingExecutor) {
  auto blocking = std::make_shared<QueueExecutor>();
  int fetches = 0;
  int updates = 0;
  MeshDirectoryCache cache(
      [&fetches]() {
        ++fetches;
        return OneNode();
      },
      blocking);
  cache.SetOnUpdated([&updates]() { ++updates; });
  cache.RequestRefresh();
  cache.RequestRefresh(); // in flight: no second fetch
  EXPECT_EQ(fetches, 0) << "not on the caller";
  EXPECT_EQ(blocking->RunAll(), 1u);
  EXPECT_EQ(fetches, 1);
  EXPECT_EQ(updates, 1);
  ASSERT_EQ(cache.Snapshot().size(), 1u);
}

TEST(MeshDirectoryCacheTest, AsyncResultsAreAppliedOnTheBlockingExecutor) {
  auto blocking = std::make_shared<QueueExecutor>();
  std::function<void(Roe<std::vector<MeshDirectoryNode>>)> complete;
  MeshDirectoryCache cache(nullptr, blocking);
  cache.SetAsyncFetcher([&complete](auto done) { complete = std::move(done); });
  cache.RequestRefresh();
  ASSERT_TRUE(complete);
  complete(OneNode()); // e.g. on the mesh's I/O lane
  EXPECT_TRUE(cache.Snapshot().empty()) << "applying persists to disk: not where the completion ran";
  blocking->RunAll();
  EXPECT_EQ(cache.Snapshot().size(), 1u);
}

TEST(MeshDirectoryCacheTest, AResultArrivingAfterDestructionIsDropped) {
  auto blocking = std::make_shared<QueueExecutor>();
  int fetches = 0;
  {
    MeshDirectoryCache cache(
        [&fetches]() {
          ++fetches;
          return OneNode();
        },
        blocking);
    cache.RequestRefresh();
  }
  EXPECT_EQ(blocking->RunAll(), 1u); // the fetch still runs; its result touches nothing
  EXPECT_EQ(fetches, 1);
}

TEST(MeshDirectoryCacheTest, PersistAndLoadLastGood) {
  const auto* info = ::testing::UnitTest::GetInstance();
  const std::string path =
      (std::filesystem::temp_directory_path() / ("pp_mesh_dir_cache_" + std::to_string(info->random_seed()) + ".json"))
          .string();
  std::filesystem::remove(path);

  common::Object root;
  root.set("schema_version", int64_t{2});
  common::Object node;
  node.set("peer_id", "12D3KooWCached");
  node.set("circuit_relay", true);
  node.set("media_relay", true);
  std::vector<common::Value> mas;
  mas.emplace_back("/ip4/1.1.1.1/udp/443/adp/2/p2p/12D3KooWCached");
  node.set("multiaddrs", common::makeArray(std::move(mas)));
  std::vector<common::Value> rows;
  rows.emplace_back(std::make_shared<common::Object>(std::move(node)));
  root.set("nodes", common::makeArray(std::move(rows)));
  ASSERT_TRUE(AtomicFileWrite::Write(path, common::DumpJson(root, 2)));

  MeshDirectoryCache cache([]() -> Roe<std::vector<MeshDirectoryNode>> { return Error("no net"); }, nullptr);
  cache.SetPersistPath(path);
  cache.LoadPersisted();
  const auto snap = cache.Snapshot();
  ASSERT_EQ(snap.size(), 1u);
  EXPECT_EQ(snap[0].peer_id, "12D3KooWCached");
  ASSERT_EQ(snap[0].multiaddrs.size(), 1u);
  EXPECT_TRUE(snap[0].circuit_relay);
  std::filesystem::remove(path);
}

// A row's relays reach the node it flattens to, and the last-good list keeps them.
TEST(MeshDirectoryCacheTest, ARowsRelaysReachItsNodeAndPersist) {
  const std::string home = "QmXoypizjW3WknFiJnKLwHCnL72vedxjQkDDP1mXWo6uco";
  const std::string relay = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";
  MeshNodeHit hit;
  hit.account_id = "account:home";
  hit.endpoints.push_back(DirectoryEndpoint{home, {}, 1, {relay}});
  const auto nodes = MeshDirectoryNodesFromHits({hit});
  ASSERT_EQ(nodes.size(), 1u);
  EXPECT_EQ(nodes[0].relays, (std::vector<std::string>{relay}));

  const auto* info = ::testing::UnitTest::GetInstance();
  const std::string path = (std::filesystem::temp_directory_path() /
                            ("pp_mesh_dir_cache_relays_" + std::to_string(info->random_seed()) + ".json"))
                               .string();
  std::filesystem::remove(path);
  auto blocking = std::make_shared<QueueExecutor>();
  MeshDirectoryCache saved([nodes]() -> Roe<std::vector<MeshDirectoryNode>> { return nodes; }, blocking);
  saved.SetPersistPath(path);
  saved.RequestRefresh();
  ASSERT_EQ(blocking->RunAll(), 1u);
  MeshDirectoryCache loaded([]() -> Roe<std::vector<MeshDirectoryNode>> { return Error("no net"); }, nullptr);
  loaded.SetPersistPath(path);
  loaded.LoadPersisted();
  const auto snap = loaded.Snapshot();
  ASSERT_EQ(snap.size(), 1u);
  EXPECT_EQ(snap[0].relays, (std::vector<std::string>{relay}));
  std::filesystem::remove(path);
}

// 10.2.0: the list is saved with its source, and a list saved from another source is not loaded; a file without a
// source (saved before) is loaded as before.
TEST(MeshDirectoryCacheTest, AListSavedFromAnotherSourceIsNotLoaded) {
  const auto* info = ::testing::UnitTest::GetInstance();
  const std::string path = (std::filesystem::temp_directory_path() /
                            ("pp_mesh_dir_cache_source_" + std::to_string(info->random_seed()) + ".json"))
                               .string();
  std::filesystem::remove(path);
  {
    MeshDirectoryCache cache(
        []() -> Roe<std::vector<MeshDirectoryNode>> {
          MeshDirectoryNode node;
          node.peer_id = "12D3KooWFromA";
          node.multiaddrs = {"/ip4/1.1.1.1/udp/443/adp/2/p2p/12D3KooWFromA"};
          return std::vector<MeshDirectoryNode>{node};
        },
        nullptr);
    cache.SetPersistPath(path);
    cache.SetSource("https://a.example.test/api/relay");
    cache.RequestRefresh();
    ASSERT_EQ(cache.Snapshot().size(), 1u);
  }
  {
    std::ifstream in(path);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    EXPECT_NE(text.find("\"source\": \"https://a.example.test/api/relay\""), std::string::npos) << text;
  }
  const auto load_with = [&path](const std::string& source) {
    MeshDirectoryCache cache([]() -> Roe<std::vector<MeshDirectoryNode>> { return Error("no net"); }, nullptr);
    cache.SetPersistPath(path);
    cache.SetSource(source);
    cache.LoadPersisted();
    return cache.Snapshot().size();
  };
  EXPECT_EQ(load_with("https://a.example.test/api/relay"), 1u) << "its own source";
  EXPECT_EQ(load_with("https://b.example.test/api/relay"), 0u) << "another directory's list is not taken";
  EXPECT_EQ(load_with(""), 1u) << "a cache told no source loads what is there";

  // A file from before 10.2.0 (no source) loads under any source.
  std::string text;
  {
    std::ifstream in(path);
    text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  auto root = common::TryParseObject(text);
  ASSERT_TRUE(root);
  root->erase("source");
  ASSERT_TRUE(AtomicFileWrite::Write(path, common::DumpJson(*root, 2)));
  EXPECT_EQ(load_with("https://b.example.test/api/relay"), 1u);
  std::filesystem::remove(path);
}

// The file saved before the release-1 cutover (schema_version 1) is ignored, and rewritten at the next good refresh.
TEST(MeshDirectoryCacheTest, AFileOfAnotherSchemaIsIgnoredAndRewritten) {
  const auto* info = ::testing::UnitTest::GetInstance();
  const std::string path =
      (std::filesystem::temp_directory_path() / ("pp_mesh_dir_schema_" + std::to_string(info->random_seed()) + ".json"))
          .string();
  std::filesystem::remove(path);
  common::Object root;
  root.set("schema_version", int64_t{1});
  common::Object node;
  node.set("peer_id", "QmPreCutover");
  node.set("multiaddrs", common::makeArray({common::Value("/ip4/1.1.1.1/udp/443/adp/2/p2p/QmPreCutover")}));
  root.set("nodes", common::makeArray({common::Value(std::make_shared<common::Object>(std::move(node)))}));
  ASSERT_TRUE(AtomicFileWrite::Write(path, common::DumpJson(root, 2)));

  MeshDirectoryCache cache(
      []() -> Roe<std::vector<MeshDirectoryNode>> {
        MeshDirectoryNode fresh;
        fresh.peer_id = "QmFresh";
        fresh.multiaddrs = {"/ip4/2.2.2.2/udp/443/adp/2/p2p/QmFresh"};
        return std::vector<MeshDirectoryNode>{fresh};
      },
      nullptr);
  cache.SetPersistPath(path);
  cache.LoadPersisted();
  EXPECT_TRUE(cache.Snapshot().empty()) << "schema 1: ignored";

  cache.RequestRefresh();
  std::string body;
  {
    // Closed before the remove below: Windows does not delete a file that is open.
    std::ifstream in(path);
    body.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  auto saved = common::TryParseObject(body);
  ASSERT_TRUE(saved.has_value());
  EXPECT_EQ(saved->getIf<int64_t>("schema_version").value_or(0), 2) << "rewritten";
  EXPECT_NE(body.find("QmFresh"), std::string::npos);
  EXPECT_EQ(body.find("QmPreCutover"), std::string::npos);
  std::filesystem::remove(path);
}

MeshDirectoryNode NodeOnWire(const std::string& peer, const int amp_wire) {
  MeshDirectoryNode node;
  node.peer_id = peer;
  node.amp_wire = amp_wire;
  node.node_version = amp_wire > 0 ? "4.1.0" : "";
  return node;
}

// Rule 4: what a node says it runs reaches the cache through either directory, survives a restart, and a node
// that says it speaks another wire version is dropped (on refresh and on load); one that says nothing stays.
TEST(MeshDirectoryCacheTest, NodesOfAnotherWireVersionAreDroppedAndClaimsPersist) {
  MeshNodeHit hit;
  hit.account_id = "account:new";
  hit.amp_wire = pp::adp::kWireVersion;
  hit.node_version = "4.1.0";
  hit.features = {"hop_data_lane"};
  DirectoryEndpoint ep;
  ep.peer_id = "12D3KooWNew";
  hit.endpoints.push_back(ep);
  const auto from_hits = MeshDirectoryNodesFromHits({hit});
  ASSERT_EQ(from_hits.size(), 1u);
  EXPECT_EQ(from_hits[0].amp_wire, pp::adp::kWireVersion);
  EXPECT_EQ(from_hits[0].node_version, "4.1.0");
  EXPECT_EQ(from_hits[0].features, hit.features);

  const auto* info = ::testing::UnitTest::GetInstance();
  const std::string path =
      (std::filesystem::temp_directory_path() / ("pp_mesh_dir_wire_" + std::to_string(info->random_seed()) + ".json"))
          .string();
  std::filesystem::remove(path);
  const int other = pp::adp::kWireVersion + 1;
  {
    MeshDirectoryCache cache(
        [&]() -> Roe<std::vector<MeshDirectoryNode>> {
          return std::vector<MeshDirectoryNode>{NodeOnWire("QmSilent", 0), NodeOnWire("QmOurs", pp::adp::kWireVersion),
                                                NodeOnWire("QmOther", other)};
        },
        nullptr);
    cache.SetPersistPath(path);
    cache.RequestRefresh();
    const auto snap = cache.Snapshot();
    ASSERT_EQ(snap.size(), 2u);
    EXPECT_EQ(snap[0].peer_id, "QmSilent") << "a node that says nothing is dialed as before";
    EXPECT_EQ(snap[1].peer_id, "QmOurs");
    EXPECT_EQ(snap[1].node_version, "4.1.0");
  }
  {
    MeshDirectoryCache restarted([]() -> Roe<std::vector<MeshDirectoryNode>> { return Error("no net"); }, nullptr);
    restarted.SetPersistPath(path);
    restarted.LoadPersisted();
    const auto snap = restarted.Snapshot();
    ASSERT_EQ(snap.size(), 2u);
    EXPECT_EQ(snap[1].amp_wire, pp::adp::kWireVersion) << "the claim survives a restart";
  }
  std::filesystem::remove(path);

  const auto kept = WithoutOtherWireVersions({NodeOnWire("QmOther", other)});
  EXPECT_TRUE(kept.empty());
}

TEST(NameDirectoryTest, ListServiceMapsMeshNodes) {
  FakeDirectoryClient fake;
  MeshNodeHit hit;
  hit.account_id = "account:node";
  hit.seq = 3;
  DirectoryEndpoint ep;
  ep.peer_id = "12D3KooWList";
  ep.multiaddrs = {"/ip4/1.2.3.4/udp/443/adp/2/p2p/12D3KooWList"};
  hit.endpoints.push_back(ep);
  fake.mesh_nodes.push_back(hit);

  DirectoryClientNameDirectory names(fake);
  auto records = names.ListService("mesh_node");
  ASSERT_TRUE(static_cast<bool>(records));
  ASSERT_EQ(records->size(), 1u);
  EXPECT_EQ(records->front().account_id, "account:node");
  EXPECT_EQ(records->front().peer_id, "12D3KooWList");
  EXPECT_EQ(records->front().seq, 3);
  EXPECT_EQ(records->front().entity_kind, "mesh_node");
}

TEST(NameDirectoryTest, ResolveByAccount) {
  FakeDirectoryClient fake;
  fake.person.hit_id = "account:alice";
  fake.person.account_id = "account:alice";
  fake.person.nickname = "Alice";
  fake.person.entity_kind = "person";
  fake.person.seq = 2;
  DirectoryEndpoint ep;
  ep.peer_id = "12D3KooWAlice";
  fake.person.endpoints.push_back(ep);

  DirectoryClientNameDirectory names(fake);
  auto record = names.Resolve("account:alice");
  ASSERT_TRUE(static_cast<bool>(record));
  EXPECT_EQ(record->name, "account:alice");
  EXPECT_EQ(record->peer_id, "12D3KooWAlice");
  EXPECT_EQ(record->entity_kind, "person");
  EXPECT_EQ(record->seq, 2);
}

} // namespace
} // namespace pp::mesh
