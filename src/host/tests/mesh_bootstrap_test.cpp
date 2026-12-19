#include "mesh/host/MeshBootstrap.h"
#include "mesh/host/MeshRegistration.h"

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

// The mesh's bootstrap (pp-specs mesh-node-boundary MB001–MB003): what it derives from a host's seeds and directory
// rows, and the owner registrations its hosts add their own entries with.

namespace pp::mesh {
namespace {

const std::string kNode1 = "12D3KooWNode1";
const std::string kNode2 = "12D3KooWNode2";
const std::string kSeed = "12D3KooWSeed";

std::string Adp(const std::string& host, const std::string& peer_id) {
  return "/ip4/" + host + "/udp/443/adp/2/p2p/" + peer_id;
}

MeshDirectoryNode Row(const std::string& peer_id, std::vector<std::string> multiaddrs) {
  MeshDirectoryNode row;
  row.peer_id = peer_id;
  row.multiaddrs = std::move(multiaddrs);
  return row;
}

MeshDirectoryNode Relay(const std::string& peer_id, std::vector<std::string> multiaddrs) {
  MeshDirectoryNode row = Row(peer_id, std::move(multiaddrs));
  row.circuit_relay = true;
  return row;
}

// The directory's nodes first, one per PeerId at its own preferred address; then the configured seeds not already
// there. A node with nothing to dial leaves its PeerId to a configured seed.
TEST(MeshBootstrapTest, EffectiveSeedsPutTheDirectoryFirstAndTellEachOrigin) {
  const std::vector<std::string> configured = {Adp("54.0.0.9", kSeed), Adp("54.0.0.1", kNode1)};
  const std::vector<MeshDirectoryNode> rows = {
      Row(kNode1, {Adp("54.0.0.2", "12D3KooWOther"), Adp("54.0.0.1", kNode1)}),
      Row(kNode1, {Adp("54.0.0.3", kNode1)}), // the same PeerId again: the first row wins
      Row(kNode2, {}),                        // nothing to dial
      Row("", {Adp("54.0.0.4", "12D3KooWNoId")}),
  };
  const auto seeds = EffectiveMeshSeeds(configured, rows);
  ASSERT_EQ(seeds.size(), 2u);
  EXPECT_EQ(seeds[0].peer_id, kNode1);
  EXPECT_EQ(seeds[0].multiaddr, Adp("54.0.0.1", kNode1)) << "its own address, not another PeerId's";
  EXPECT_EQ(seeds[0].origin, MeshSeedOrigin::Configured) << "configured too: the host's choice";
  EXPECT_TRUE(seeds[0].trusted_relay);
  EXPECT_EQ(seeds[1].peer_id, kSeed);
  EXPECT_EQ(seeds[1].origin, MeshSeedOrigin::Configured);
  EXPECT_TRUE(seeds[1].trusted_relay) << "a configured seed is a trusted relay";

  // A configured seed fills in for a node with nothing to dial.
  const auto filled = EffectiveMeshSeeds({Adp("54.0.0.8", kNode2)}, {Row(kNode2, {})});
  ASSERT_EQ(filled.size(), 1u);
  EXPECT_EQ(filled[0].origin, MeshSeedOrigin::Configured);
}

// An org seed that lists itself in the directory stays a configured, trusted seed: the directory's address and place,
// the host's trust (a relay-only-through-trusted call must not lose it).
TEST(MeshBootstrapTest, AConfiguredSeedInTheDirectoryStaysConfiguredAndTrusted) {
  const std::vector<std::string> configured = {Adp("54.0.0.9", kSeed)};
  const std::vector<MeshDirectoryNode> rows = {Relay(kNode1, {Adp("54.0.0.1", kNode1)}),
                                               Row(kSeed, {Adp("54.0.0.10", kSeed)})};
  const auto seeds = EffectiveMeshSeeds(configured, rows);
  ASSERT_EQ(seeds.size(), 2u);
  EXPECT_EQ(seeds[0].peer_id, kNode1);
  EXPECT_EQ(seeds[0].origin, MeshSeedOrigin::DirectoryNode);
  EXPECT_FALSE(seeds[0].trusted_relay);
  EXPECT_EQ(seeds[1].peer_id, kSeed);
  EXPECT_EQ(seeds[1].multiaddr, Adp("54.0.0.10", kSeed)) << "the directory's address and place";
  EXPECT_EQ(seeds[1].origin, MeshSeedOrigin::Configured) << "the host configured it";
  EXPECT_TRUE(seeds[1].trusted_relay);
}

// A host asks a directory node only for what its row says it offers: relays for circuit_relay, DHT lookups for dht,
// the directory never (no row says it serves one). A configured seed is asked for everything: the operator named it.
TEST(MeshBootstrapTest, ANodeIsAskedOnlyForWhatItsRowOffers) {
  MeshDirectoryNode relay = Relay(kNode1, {Adp("54.0.0.1", kNode1)});
  MeshDirectoryNode dht = Row(kNode2, {Adp("54.0.0.2", kNode2)});
  dht.dht = true;
  MeshDirectoryNode home = Row("12D3KooWHome", {Adp("54.0.0.3", "12D3KooWHome")});
  home.media_relay = true; // offers neither circuit relay nor the DHT
  const MeshDirectoryNode silent = Row("12D3KooWSilent", {Adp("54.0.0.4", "12D3KooWSilent")}); // no ads: nothing
  const MeshDirectoryNode named = Row(kSeed, {Adp("54.0.0.10", kSeed)}); // configured: whatever its row says
  const std::vector<MeshDirectoryNode> rows = {relay, dht, home, silent, named};
  const std::vector<std::string> configured = {Adp("54.0.0.9", kSeed)};

  const auto ids = [&](MeshSeedUse use) {
    std::vector<std::string> out;
    for (const MeshSeed& seed : MeshSeedsFor(use, configured, rows)) {
      out.push_back(seed.peer_id);
    }
    return out;
  };
  EXPECT_EQ(ids(MeshSeedUse::Relay), (std::vector<std::string>{kNode1, kSeed}));
  EXPECT_EQ(ids(MeshSeedUse::Dht), (std::vector<std::string>{kNode2, kSeed}));
  EXPECT_EQ(ids(MeshSeedUse::Directory), (std::vector<std::string>{kSeed}));
  EXPECT_EQ(MeshSeedsFor(MeshSeedUse::Directory, configured, rows)[0].multiaddr, Adp("54.0.0.10", kSeed))
      << "still the directory's address for a configured seed";
  EXPECT_EQ(EffectiveMeshSeeds(configured, rows).size(), 2u) << "the effective seeds are the relay ones";
}

// A host's first query peers, the seeds', then its last; each once.
TEST(MeshBootstrapTest, QueryPeersRankAHostsOwnBeforeOrAfterTheDerived) {
  const std::vector<MeshSeed> seeds = {{kNode1, Adp("54.0.0.1", kNode1), MeshSeedOrigin::DirectoryNode, false},
                                       {kSeed, Adp("54.0.0.9", kSeed), MeshSeedOrigin::Configured, true}};
  EXPECT_EQ(MeshQueryPeerKeys({"provider", kSeed}, seeds, {"extra", kNode1, ""}),
            (std::vector<std::string>{"provider", kSeed, kNode1, "extra"}));
}

// A directory row as the directory serves it; the host's own row with its PeerId and addresses.
TEST(MeshBootstrapTest, RowsBecomeNodeHits) {
  MeshDirectoryNode row = Row(kNode1, {Adp("54.0.0.1", kNode1)});
  row.account_id = "account:node1";
  row.nickname = "one";
  row.media_relay = true;
  row.seq = 7;
  row.amp_wire = 2;
  row.node_version = "10.1";
  const MeshNodeHit hit = NodeHitFromDirectoryRow(row);
  EXPECT_EQ(hit.account_id, "account:node1");
  EXPECT_EQ(hit.nickname, std::optional<std::string>("one"));
  EXPECT_EQ(hit.entity_kind, "mesh_node");
  EXPECT_TRUE(hit.capabilities.media_relay);
  EXPECT_EQ(hit.seq, 7);
  EXPECT_EQ(hit.amp_wire, 2);
  ASSERT_EQ(hit.endpoints.size(), 1u);
  EXPECT_EQ(hit.endpoints[0].peer_id, kNode1);
  EXPECT_EQ(hit.endpoints[0].multiaddrs, row.multiaddrs);

  MeshOwnRow own;
  own.account_id = "account:me";
  own.signing_public_key_b64 = "AQID";
  own.capabilities.circuit_relay = true;
  own.node_version = "13.9";
  const MeshNodeHit mine = OwnNodeHit(own, "12D3KooWMe", {Adp("54.0.0.5", "12D3KooWMe")}, 3);
  EXPECT_EQ(mine.account_id, "account:me");
  EXPECT_EQ(mine.signing_public_key_b64, std::optional<std::string>("AQID")) << "carried as the host gave it";
  EXPECT_TRUE(mine.capabilities.circuit_relay);
  EXPECT_EQ(mine.amp_wire, 3);
  ASSERT_EQ(mine.endpoints.size(), 1u);
  EXPECT_EQ(mine.endpoints[0].peer_id, "12D3KooWMe");
  EXPECT_TRUE(OwnNodeHit(own, "", {}, 3).endpoints.empty()) << "no PeerId: no endpoint";
}

// Owner registrations: each owner adds and takes back only its own; a shared entry stays while either holds it; a
// registration outliving its lists is harmless; moving one moves the ownership.
TEST(MeshBootstrapTest, OwnersAddAndTakeBackOnlyTheirOwn) {
  auto lists = std::make_shared<MeshOwnerLists>();
  std::atomic<int> changes{0};
  lists->SetOnChanged([&changes](MeshOwnerLists::Kind) { ++changes; });
  const auto kind = MeshOwnerLists::Kind::AppProtocols;
  MeshRegistration ledger(lists, kind, lists->Add(kind, {"/ledger/1", "/shared/1"}));
  MeshRegistration relay(lists, kind, lists->Add(kind, {"/relay/1", "/shared/1"}));
  EXPECT_EQ(lists->List(kind), (std::vector<std::string>{"/ledger/1", "/shared/1", "/relay/1"}));
  EXPECT_TRUE(lists->List(MeshOwnerLists::Kind::QueryPeersBefore).empty()) << "kinds are apart";

  ledger.Release();
  EXPECT_FALSE(ledger);
  EXPECT_EQ(lists->List(kind), (std::vector<std::string>{"/relay/1", "/shared/1"})) << "the shared one stays";

  MeshRegistration moved = std::move(relay);
  EXPECT_FALSE(relay);
  EXPECT_TRUE(moved);
  EXPECT_EQ(lists->List(kind).size(), 2u);
  {
    MeshRegistration gone = std::move(moved);
  }
  EXPECT_TRUE(lists->List(kind).empty()) << "taken back when its holder went";
  EXPECT_EQ(changes.load(), 4);

  MeshRegistration orphan(lists, kind, lists->Add(kind, {"/late/1"}));
  lists.reset();    // the host went first
  orphan.Release(); // nothing to take back from: harmless
  EXPECT_FALSE(orphan);
}

} // namespace
} // namespace pp::mesh
