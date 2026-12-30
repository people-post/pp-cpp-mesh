// The routing table's subnet share (docs/DHT.md § 4.2 Diversity, § 6 Eclipse) counts the network each entry was heard
// from on, and an entry is dialled at an address on the IP its peer was just seen at: whatever a hint names it at, and
// whatever its own record names first. Nodes are full DHT hosts on one hub; the host under test is H.
#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "amp/link/InboundReply.h"
#include "common/SettledWait.h"
#include "common/ValueJson.h"
#include "crypto/MlDsa.h"
#include "mesh/dht/AmpDhtProtocol.h"
#include "mesh/dht/DhtKey.h"
#include "mesh/dht/DhtRecordCodec.h"
#include "mesh/dht/DhtTypes.h"
#include "mesh/testing/delayed_datagram_io.h"
#include "mesh/testing/mesh_harness_support.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

/** A target nobody is: a walk for it asks the closest it can find. */
const std::string kNobody = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";

struct Node {
  std::unique_ptr<pp::amp::AmpStack> stack;
  std::unique_ptr<AmpDhtProtocol> dht;
  pp::amp::MshIdentity identity;
  std::string peer_id;
  std::string ma;
  pp::adp::IpEndpoint addr;
  std::vector<std::shared_ptr<pp::amp::ChannelSession>> sessions;
  pp::amp::AmpRuntime& Runtime() { return stack->Runtime(); }
};

struct Net {
  static constexpr int64_t kHalfRttMs = 10;
  std::shared_ptr<pp::adp::VirtualClock> clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub = pp::adp::MemoryDatagramIo::MakeHub();
  std::vector<std::unique_ptr<Node>> nodes;

  ~Net() {
    for (auto& node : nodes) {
      if (node->dht) {
        node->dht->Stop();
      }
      node->Runtime().RemoveProtocolHandler(kDhtProtocolId);
      node->sessions.clear();
    }
  }

  Node& Make(const pp::adp::IpEndpoint addr) {
    auto node = std::make_unique<Node>();
    auto keys = crypto::MlDsa::GenerateKeyPair();
    EXPECT_TRUE(static_cast<bool>(keys));
    node->identity.ml_dsa_secret_key = std::move(keys->secret_key);
    node->identity.ml_dsa_public_key = std::move(keys->public_key);
    node->peer_id = test::DeriveTestPeerId(node->identity.ml_dsa_public_key).valueOr("");
    auto io = std::make_shared<test::DelayedDatagramIo>(std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr), clock,
                                                        kHalfRttMs);
    auto stack = test::MakeHarnessStack(io, clock, node->identity, node->peer_id);
    EXPECT_TRUE(static_cast<bool>(stack));
    node->stack = std::move(*stack);
    node->ma = pp::amp::FormatAdpMultiaddr(addr, node->peer_id).valueOr("");
    node->addr = addr;
    node->Runtime().SetAcceptInbound(true);
    node->Runtime().Start();
    nodes.push_back(std::move(node));
    return *nodes.back();
  }

  struct Options {
    size_t k = DhtRoutingTable::kDefaultK;
    DhtLookupMode lookup = DhtLookupMode::QueryPeers;
    std::function<bool(const std::string&)> held_down;
  };

  void StartDht(Node& node, std::vector<std::string> listen, std::vector<std::string> query_peers,
                const Options& options) {
    node.dht = std::make_unique<AmpDhtProtocol>(node.Runtime(), AmpDhtProtocol::WorkerPost{},
                                                DhtClocks{.steady_ms = [c = clock] { return c->NowMs(); }});
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = node.peer_id;
    cfg.listen_multiaddrs = std::move(listen);
    cfg.device_signing_secret = node.identity.ml_dsa_secret_key;
    cfg.device_signing_public = node.identity.ml_dsa_public_key;
    cfg.query_peer_keys = std::move(query_peers);
    cfg.participate = true;
    cfg.lookup = options.lookup;
    cfg.tunables.k_bucket_size = static_cast<int>(options.k);
    if (options.held_down) {
      cfg.reach_held_down = options.held_down;
    }
    node.dht->Configure(cfg);
    node.dht->Start();
  }
  void StartDht(Node& node, std::vector<std::string> listen, std::vector<std::string> query_peers) {
    StartDht(node, std::move(listen), std::move(query_peers), Options{});
  }

  /**
   * A scripted DHT server on `node`: answers find_peer with no record and `hints` (peer → the address it names), and
   * ping with a pong, as a participant.
   */
  void Script(Node& node, std::map<std::string, std::string> hints) {
    const pp::amp::ChannelPolicy policy =
        pp::amp::InboundReplyPolicy(pp::amp::ControlJsonChannelPolicy(std::chrono::seconds(30)));
    pp::amp::AmpRuntime* rt = &node.Runtime();
    Node* at = &node;
    node.Runtime().SetProtocolHandler(
        kDhtProtocolId, [rt, at, policy, hints](pp::amp::LinkHandle link, const std::string&, const uint32_t id) {
          auto holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
          *holder = rt->BindChannel(link, id, policy, [holder, at, hints](Roe<std::vector<uint8_t>> frame) {
            if (!frame || !*holder) {
              return false;
            }
            const auto request = common::TryParseObject(std::string(frame->begin(), frame->end()));
            if (!request) {
              return false;
            }
            common::Object reply;
            const std::string op = request->getString("op").value_or("");
            reply.set("req_id", request->getString("req_id").value_or(""));
            reply.set("version", int64_t{kDhtWireVersion});
            reply.set("participant", true);
            if (op == "find_peer") {
              reply.set("op", "find_peer_result");
              reply.set("peer_id", request->getString("peer_id").value_or(""));
              reply.set("records", common::makeArray({}));
              std::vector<DhtCloserPeer> closer;
              for (const auto& [peer, addr] : hints) {
                closer.push_back({peer, addr});
              }
              reply.set("closer_peers", DhtCloserPeersToArray(closer));
            } else {
              reply.set("op", "pong");
              reply.set("peer_id", at->peer_id);
            }
            const std::string body = common::DumpJson(reply);
            (void)(*holder)->Send(std::vector<uint8_t>(body.begin(), body.end()));
            return true;
          });
          at->sessions.push_back(*holder);
        });
  }

  void Pump(const int64_t step_ms = 5) {
    clock->Advance(step_ms);
    for (auto& node : nodes) {
      (void)node->Runtime().Drive();
    }
  }
  void PumpFor(const int64_t ms, const int64_t step_ms = 5) {
    for (int64_t t = 0; t < ms; t += step_ms) {
      Pump(step_ms);
    }
  }
  void PumpUntil(const std::function<bool()>& done, const int64_t ms) {
    for (int64_t t = 0; t < ms && !done(); t += 5) {
      Pump();
    }
  }

  /** H walks toward `target` to its end. */
  void Walk(Node& h, const std::string& target) {
    SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
    h.dht->FindPeer(target, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
    PumpUntil([&] { return wait.IsSettled(); }, 20'000);
    ASSERT_TRUE(wait.IsSettled());
    PumpFor(500);
  }
};

pp::adp::IpEndpoint V4(const uint8_t a, const uint8_t b, const uint8_t c, const uint8_t d) {
  return pp::adp::IpEndpoint::V4(a, b, c, d, 1000);
}

std::string At(const pp::adp::IpEndpoint& endpoint, const std::string& peer_id) {
  return pp::amp::FormatAdpMultiaddr(endpoint, peer_id).valueOr("");
}

int TopBit(const std::string& peer_id) {
  return ((*DhtKeyOfPeerId(peer_id))[0] >> 7) & 1;
}

/** The most of `peers` in one bucket of `table`, and how many it holds in all. */
std::pair<size_t, size_t> MostInOneBucket(const DhtRoutingTable& table, const std::set<std::string>& peers) {
  size_t most = 0;
  size_t total = 0;
  for (int i = 0; i < 256; ++i) {
    size_t here = 0;
    for (const DhtContact& c : table.InBucket(i)) {
      here += peers.count(c.peer_id);
    }
    most = std::max(most, here);
    total += here;
  }
  return {most, total};
}

// Three peers of one /24 (10.50.1), all in H's farthest bucket and known to H where they are, answer H's walk as
// participants with no record; the server R names each at an address on another /24. Two of them take places in the
// bucket, each at the address H reached it at and under that network: the hints name nothing. R, H's query peer, is
// an entry where H dialled it, under its own network.
TEST(DhtSubnetShareTest, ABucketHoldsAtMostTwoPeersAnsweringFromOneNetworkWhateverAHintNames) {
  Net net;
  Node& h = net.Make(V4(10, 1, 1, 10));
  Node& r = net.Make(V4(10, 2, 2, 10));
  std::vector<Node*> peers;
  for (int i = 0; peers.size() < 3 && i < 64; ++i) {
    Node& p = net.Make(V4(10, 50, 1, static_cast<uint8_t>(20 + i)));
    if (TopBit(p.peer_id) != TopBit(h.peer_id)) {
      peers.push_back(&p);
    }
  }
  ASSERT_EQ(peers.size(), 3u);
  std::map<std::string, std::string> hints;
  std::set<std::string> ids;
  for (size_t i = 0; i < peers.size(); ++i) {
    hints[peers[i]->peer_id] = At(V4(10, static_cast<uint8_t>(60 + i), 1, 10), peers[i]->peer_id);
    ids.insert(peers[i]->peer_id);
    net.StartDht(*peers[i], {peers[i]->ma}, {}); // takes part, publishes nowhere: H holds no record of it
    ASSERT_TRUE(h.Runtime().RegisterEndpoint(peers[i]->peer_id, peers[i]->ma).isOk());
  }
  net.Script(r, hints);
  ASSERT_TRUE(h.Runtime().RegisterEndpoint(r.peer_id, r.ma).isOk());
  net.StartDht(h, {h.ma}, {r.peer_id}, Net::Options{.lookup = DhtLookupMode::Walk});
  net.PumpFor(2'000);
  net.Walk(h, kNobody);

  const auto [most, total] = MostInOneBucket(h.dht->RoutingTable(), ids);
  EXPECT_EQ(most, DhtRoutingTable::kMaxPerSubnet);
  EXPECT_EQ(total, DhtRoutingTable::kMaxPerSubnet);
  for (Node* p : peers) {
    if (const auto entry = h.dht->RoutingTable().Find(p->peer_id)) {
      EXPECT_EQ(entry->multiaddr, p->ma) << "where H reached it, not the hint's";
      EXPECT_EQ(entry->network, "ip4:10.50.1");
    }
  }
  const auto query_peer = h.dht->RoutingTable().Find(r.peer_id);
  ASSERT_TRUE(query_peer.has_value()) << "a query peer answering as a participant is an entry";
  EXPECT_EQ(query_peer->multiaddr, r.ma);
  EXPECT_EQ(query_peer->network, "ip4:10.2.2");
}

// 20 peers of one /24 (10.50.1), each with a signed record whose first address is on a /24 of its own, keep a link to
// H, their query peer: they STORE their records there and look up through it. H's buckets hold at most two of them,
// each at its address on the IP its link came from (the second its record names), under that network. With k = 4 and
// honest newcomers (each on a /24 of its own) arriving once the party's entries are quiet, the full buckets ping their
// oldest: the share holds after the pings too.
void PartyOfOneNetwork(const size_t k, const bool then_newcomers) {
  Net net;
  Node& h = net.Make(V4(10, 1, 1, 10));
  net.StartDht(h, {h.ma}, {}, Net::Options{.k = k});
  std::vector<Node*> party;
  std::set<std::string> ids;
  for (int i = 0; i < 20; ++i) {
    Node& p = net.Make(V4(10, 50, 1, static_cast<uint8_t>(20 + i)));
    const std::string elsewhere = At(V4(10, static_cast<uint8_t>(100 + i), 1, 10), p.peer_id);
    ASSERT_TRUE(p.Runtime().RegisterEndpoint(h.peer_id, h.ma).isOk());
    net.StartDht(p, {elsewhere, p.ma}, {h.peer_id}, Net::Options{.k = k});
    party.push_back(&p);
    ids.insert(p.peer_id);
    net.PumpFor(200);
  }
  net.PumpFor(10'000);
  const DhtRoutingTable& table = h.dht->RoutingTable();
  const auto [most, total] = MostInOneBucket(table, ids);
  EXPECT_EQ(most, DhtRoutingTable::kMaxPerSubnet) << "after their stores";
  EXPECT_GE(total, 3u);
  for (Node* p : party) {
    if (const auto entry = table.Find(p->peer_id)) {
      EXPECT_EQ(entry->multiaddr, p->ma) << "on its link's IP, not its record's first";
      EXPECT_EQ(entry->network, "ip4:10.50.1");
    }
  }
  if (!then_newcomers) {
    return;
  }
  net.PumpFor(16 * 60'000, 50); // the party's entries go quiet
  for (int i = 0; i < 24; ++i) {
    Node& n = net.Make(V4(10, 200, static_cast<uint8_t>(i), 10));
    ASSERT_TRUE(n.Runtime().RegisterEndpoint(h.peer_id, h.ma).isOk());
    net.StartDht(n, {n.ma}, {h.peer_id}, Net::Options{.k = k});
    net.PumpFor(20'000, 50); // a ping ends before the next newcomer
  }
  net.PumpFor(30'000, 50);
  EXPECT_LE(MostInOneBucket(table, ids).first, DhtRoutingTable::kMaxPerSubnet) << "after the quiet pings";
}

TEST(DhtSubnetShareTest, ABucketHoldsAtMostTwoPeersStoringFromOneNetworkWhateverTheirRecordsName) {
  PartyOfOneNetwork(DhtRoutingTable::kDefaultK, false);
}

TEST(DhtSubnetShareTest, ABucketHoldsAtMostTwoPeersOfOneNetworkAfterTheQuietPings) {
  PartyOfOneNetwork(4, true);
}

// A walk's self answer: P answers H's walk for P with its own record, whose first address is on another /24. P's entry
// is at its address on the IP H reached it at, under that network.
TEST(DhtSubnetShareTest, ASelfAnswerTakesTheAddressOnTheLinksIpNotTheRecordsFirst) {
  Net net;
  Node& h = net.Make(V4(10, 1, 1, 10));
  Node& p = net.Make(V4(10, 50, 1, 20));
  const std::string elsewhere = At(V4(10, 70, 1, 10), p.peer_id);
  net.StartDht(p, {elsewhere, p.ma}, {});
  net.PumpFor(2'000); // its record, signed, in its own store
  ASSERT_TRUE(p.dht->LocalRecord(p.peer_id).has_value());
  ASSERT_EQ(PeerRoutingRecordDialAddr(*p.dht->LocalRecord(p.peer_id)), elsewhere);
  ASSERT_TRUE(h.Runtime().RegisterEndpoint(p.peer_id, p.ma).isOk());
  net.StartDht(h, {h.ma}, {p.peer_id}, Net::Options{.lookup = DhtLookupMode::Walk});
  net.PumpFor(2'000);
  net.Walk(h, p.peer_id);
  const auto entry = h.dht->RoutingTable().Find(p.peer_id);
  ASSERT_TRUE(entry.has_value());
  EXPECT_EQ(entry->multiaddr, p.ma);
  EXPECT_EQ(entry->network, "ip4:10.50.1");
}

// A candidate: R's answer names P at an address on another /24, while H knows where P is. Its ping reaches P there, and
// P's pong admits it at that address, under the network the pong came from: the hint names nothing.
TEST(DhtSubnetShareTest, ACandidateIsCountedUnderTheNetworkItsPongCameFromNotItsHints) {
  Net net;
  Node& h = net.Make(V4(10, 1, 1, 10));
  Node& r = net.Make(V4(10, 2, 2, 10));
  Node& p = net.Make(V4(10, 50, 1, 20));
  const std::string hinted = At(V4(10, 60, 1, 10), p.peer_id);
  net.StartDht(p, {p.ma}, {});
  net.Script(r, {{p.peer_id, hinted}});
  ASSERT_TRUE(h.Runtime().RegisterEndpoint(r.peer_id, r.ma).isOk());
  ASSERT_TRUE(h.Runtime().RegisterEndpoint(p.peer_id, p.ma).isOk());
  // P held down while H starts: its publish walk does not ask it, so the hint is only a candidate.
  auto hold = std::make_shared<std::atomic<bool>>(true);
  const std::string p_id = p.peer_id;
  net.StartDht(h, {h.ma}, {r.peer_id},
               Net::Options{.held_down = [hold, p_id](const std::string& peer) { return *hold && peer == p_id; }});
  net.PumpFor(2'000);
  ASSERT_FALSE(h.dht->RoutingTable().Contains(p.peer_id));
  *hold = false;
  net.Walk(h, kNobody); // its query peers only: R's hint waits as a candidate
  ASSERT_FALSE(h.dht->RoutingTable().Contains(p.peer_id));
  ASSERT_EQ(h.dht->RoutingTable().CandidateCount(), 1u);
  h.dht->Tick();
  net.PumpUntil([&] { return h.dht->RoutingTable().Contains(p.peer_id); }, 4'000);
  const auto entry = h.dht->RoutingTable().Find(p.peer_id);
  ASSERT_TRUE(entry.has_value()) << "its pong said it takes part";
  EXPECT_EQ(entry->multiaddr, p.ma);
  EXPECT_EQ(entry->network, "ip4:10.50.1");
  EXPECT_EQ(h.dht->Stats().candidates_admitted, 1u);
}

} // namespace
} // namespace pp::mesh
