// An entry whose every ask in a walk of the host's own failed is asked once more, by a ping, before it leaves
// (docs/DHT.md § 4.2): at the walk's end, and only when someone answered the walk. Nodes are DHT hosts on one hub; the
// host under test is H, with R (a scripted server that answers) and the entries under test in its table.
#include "mesh/dht/DhtRoutingTable.h"
#include "mesh/testing/dht_hub_net.h"

#include <gtest/gtest.h>

#include <atomic>
#include <memory>

namespace pp::mesh {
namespace {

using test::kNobody;
using test::Net;
using test::Node;
using test::V4;

/** Another target nobody is: the first walk's is not found lately, and a walk for it is answered at once. */
const std::string kNobodyElse = "QmeKYz9h9AozszFqAkRzwxx4xGheEMYRVrLHuh7EMG7Bie";

/** H (which walks for askers too) with R and G as entries, after a first walk everyone answered. */
struct TwoEntries {
  Net net;
  Node& h = net.Make(V4(10, 1, 1, 10));
  Node& r = net.Make(V4(10, 2, 2, 10));
  Node& g = net.Make(V4(10, 3, 3, 10));
  std::shared_ptr<std::atomic<bool>> g_finds = std::make_shared<std::atomic<bool>>(true);

  void Start() {
    net.Script(r, {});
    net.Script(g, {}, g_finds);
    ASSERT_TRUE(h.Runtime().RegisterEndpoint(r.peer_id, r.ma).isOk());
    ASSERT_TRUE(h.Runtime().RegisterEndpoint(g.peer_id, g.ma).isOk());
    net.StartDht(h, {h.ma}, {r.peer_id, g.peer_id}, Net::Options{.lookup = DhtLookupMode::Walk, .help = true});
    net.PumpFor(2'000);
    ASSERT_TRUE(net.Walk(h, kNobody));
    ASSERT_TRUE(h.dht->RoutingTable().Contains(r.peer_id));
    ASSERT_TRUE(h.dht->RoutingTable().Contains(g.peer_id));
    ASSERT_EQ(h.dht->Stats().failed_ask_pings, 0u) << "every ask answered";
  }
};

// G went: H's walk asks it and fails, R answers. G is pinged once at the walk's end, nobody answers, and G leaves.
TEST(DhtFailedAskPingTest, AnEntryThatWentIsPingedAfterTheWalkAndLeaves) {
  TwoEntries t;
  t.Start();
  Net::Go(t.g);
  ASSERT_TRUE(t.net.Walk(t.h, kNobodyElse));
  t.net.PumpFor(30'000);
  EXPECT_EQ(t.h.dht->Stats().failed_ask_pings, 1u);
  EXPECT_FALSE(t.h.dht->RoutingTable().Contains(t.g.peer_id)) << "its ping went unanswered";
  EXPECT_TRUE(t.h.dht->RoutingTable().Contains(t.r.peer_id));
}

// G is there but its ask failed (it read the find_peer and answered nothing): the ping at the walk's end reaches it,
// and it stays.
TEST(DhtFailedAskPingTest, AnEntryWhoseAskFailedButWhoAnswersThePingStays) {
  TwoEntries t;
  t.Start();
  t.g_finds->store(false);
  ASSERT_TRUE(t.net.Walk(t.h, kNobodyElse));
  t.net.PumpFor(30'000);
  EXPECT_EQ(t.h.dht->Stats().failed_ask_pings, 1u);
  EXPECT_TRUE(t.h.dht->RoutingTable().Contains(t.g.peer_id)) << "it answered the ping";
}

// R and G both went (or H's own network did): nobody answered the walk, so nobody is pinged, and the table stays as
// it was.
TEST(DhtFailedAskPingTest, AWalkNobodyAnsweredPingsNobody) {
  TwoEntries t;
  t.Start();
  Net::Go(t.r);
  Net::Go(t.g);
  ASSERT_TRUE(t.net.Walk(t.h, kNobodyElse));
  t.net.PumpFor(30'000);
  EXPECT_EQ(t.h.dht->Stats().failed_ask_pings, 0u);
  EXPECT_TRUE(t.h.dht->RoutingTable().Contains(t.r.peer_id));
  EXPECT_TRUE(t.h.dht->RoutingTable().Contains(t.g.peer_id));
}

// H walks for an asker, A (§ 8.4), and G's ask fails while R answers: a walk for someone else pings nobody, and the
// table stays as it was.
TEST(DhtFailedAskPingTest, AWalkForAnAskerPingsNobody) {
  TwoEntries t;
  t.Start();
  Node& a = t.net.Make(V4(10, 4, 4, 10));
  ASSERT_TRUE(a.Runtime().RegisterEndpoint(t.h.peer_id, t.h.ma).isOk());
  t.net.StartDht(a, {}, {}, Net::Options{.lookup = DhtLookupMode::Helped, .helpers = {t.h.peer_id}});
  Net::Go(t.g);
  SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
  a.dht->FindPeer(kNobodyElse, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
  t.net.PumpUntil([&] { return wait.IsSettled(); }, 20'000);
  ASSERT_TRUE(wait.IsSettled());
  t.net.PumpFor(30'000);
  const DhtOpsStats stats = t.h.dht->Stats();
  ASSERT_EQ(stats.help_walks_strangers + stats.help_walks_known, 1u) << "H walked for A";
  EXPECT_EQ(stats.failed_ask_pings, 0u);
  EXPECT_TRUE(t.h.dht->RoutingTable().Contains(t.g.peer_id));
}

} // namespace
} // namespace pp::mesh
