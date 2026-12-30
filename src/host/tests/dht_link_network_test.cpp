// The network a routing-table entry is counted under is the one of the link it was last heard from on (docs/DHT.md
// § 4.2 Diversity), read from that link's handle: a direct link's far side, and for a carried link the relay as this
// host reaches it (§ 8.3). A, the host under test, runs a DhtClient and a DhtServer over one table; B links to A
// directly and through a circuit at the relay R, each node on its own /24.
#include "mesh/dht/DhtKey.h"
#include "mesh/dht/DhtNetwork.h"
#include "mesh/dht/DhtRecordCodec.h"
#include "mesh/dht/DhtRecordStore.h"
#include "mesh/dht/DhtRoutingTable.h"
#include "mesh/dht/AmpDhtProtocol.h"
#include "mesh/dht/client/DhtClient.h"
#include "mesh/dht/serve/DhtServer.h"
#include "mesh/l4/circuit/CircuitRelayTypes.h"
#include "mesh/l4/circuit/client/CircuitClientCoordinator.h"
#include "mesh/l4/circuit/serve/CircuitRelayServer.h"
#include "mesh/testing/mesh_harness_support.h"

#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "common/ValueJson.h"
#include "crypto/MlDsa.h"

#include <gtest/gtest.h>

#include <ctime>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

struct Node {
  pp::amp::MshIdentity identity;
  std::string peer_id;
  pp::adp::IpEndpoint addr;
  std::string ma;
  std::unique_ptr<pp::amp::AmpStack> stack;
  pp::amp::AmpRuntime* runtime = nullptr;
};

/** A at 10.1.1.10, the relay R at 10.2.2.10, B at 10.3.3.10: three networks. */
class LinkNet {
public:
  static constexpr const char* kNetR = "ip4:10.2.2";
  static constexpr const char* kNetB = "ip4:10.3.3";

  std::shared_ptr<pp::adp::VirtualClock> clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub = pp::adp::MemoryDatagramIo::MakeHub();
  std::vector<std::unique_ptr<Node>> nodes;
  Node* a = nullptr;
  Node* r = nullptr;
  Node* b = nullptr;
  std::unique_ptr<DhtRecordStore> store;
  std::unique_ptr<DhtFoundRecords> found;
  std::unique_ptr<DhtRoutingTable> table;
  std::unique_ptr<DhtClient> client;
  std::unique_ptr<DhtServer> server;
  std::unique_ptr<AmpDhtProtocol> b_dht;
  std::unique_ptr<CircuitRelayServer> relay;
  std::unique_ptr<CircuitClientCoordinator> circuits;
  std::vector<std::shared_ptr<pp::amp::ChannelSession>> sessions;

  explicit LinkNet(const size_t k = DhtRoutingTable::kDefaultK) {
    a = Add(pp::adp::IpEndpoint::V4(10, 1, 1, 10, 1000));
    r = Add(pp::adp::IpEndpoint::V4(10, 2, 2, 10, 1000));
    b = Add(pp::adp::IpEndpoint::V4(10, 3, 3, 10, 1000));
    const DhtClocks clocks{.steady_ms = [c = clock] { return c->NowMs(); }};
    store = std::make_unique<DhtRecordStore>(clocks);
    found = std::make_unique<DhtFoundRecords>(clocks);
    table = std::make_unique<DhtRoutingTable>(a->peer_id, k);
    client = std::make_unique<DhtClient>(*a->runtime, *store, *found, *table, clocks);
    server = std::make_unique<DhtServer>(
        *a->runtime, *store, *table,
        DhtServer::NoteHeardOnLink(
            [this](const std::string& peer_id, const pp::amp::LinkHandle link, const PeerRoutingRecord& record) {
              client->NoteHeard(peer_id, link, record);
            }),
        DhtServer::WorkerPost{}, clocks);
    AmpDhtProtocolConfig config;
    config.local_peer_id = a->peer_id;
    config.listen_multiaddrs = {a->ma};
    config.device_signing_secret = a->identity.ml_dsa_secret_key;
    config.device_signing_public = a->identity.ml_dsa_public_key;
    config.participate = true;
    config.tunables.k_bucket_size = static_cast<int>(k);
    client->Configure(config);
    server->Configure(config);
    client->Start();
    server->Start();

    // B serves the DHT (it answers pings), and publishes nowhere.
    b_dht = std::make_unique<AmpDhtProtocol>(*b->runtime, AmpDhtProtocol::WorkerPost{}, clocks);
    AmpDhtProtocolConfig b_config;
    b_config.local_peer_id = b->peer_id;
    b_config.listen_multiaddrs = {b->ma};
    b_config.device_signing_secret = b->identity.ml_dsa_secret_key;
    b_config.device_signing_public = b->identity.ml_dsa_public_key;
    b_config.participate = true;
    b_dht->Configure(b_config);
    b_dht->Start();
  }

  ~LinkNet() {
    if (circuits) {
      circuits->Stop();
    }
    if (relay) {
      relay->Stop();
    }
    b_dht->Stop();
    server->Stop();
    client->Stop();
    sessions.clear();
  }

  Node* Add(const pp::adp::IpEndpoint& addr) {
    auto node = std::make_unique<Node>();
    auto keys = crypto::MlDsa::GenerateKeyPair();
    EXPECT_TRUE(static_cast<bool>(keys));
    node->identity.ml_dsa_secret_key = std::move(keys->secret_key);
    node->identity.ml_dsa_public_key = std::move(keys->public_key);
    node->peer_id = test::DeriveTestPeerId(node->identity.ml_dsa_public_key).valueOr("");
    node->addr = addr;
    node->ma = pp::amp::FormatAdpMultiaddr(addr, node->peer_id).valueOr("");
    auto io = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr);
    auto stack = test::MakeHarnessStack(io, clock, node->identity, node->peer_id);
    EXPECT_TRUE(static_cast<bool>(stack));
    node->stack = std::move(*stack);
    node->runtime = &node->stack->Runtime();
    node->runtime->SetAcceptInbound(true);
    node->runtime->Start();
    nodes.push_back(std::move(node));
    return nodes.back().get();
  }

  void PumpAll(const int64_t step_ms = 5) {
    clock->Advance(step_ms);
    for (auto& node : nodes) {
      if (node.get() != gone) {
        (void)node->runtime->Drive();
      }
    }
  }

  /** A node that went away: never driven again, so nothing it is sent is answered. */
  Node* gone = nullptr;

  void PumpUntil(const std::function<bool()>& done, const int rounds = 4000) {
    for (int i = 0; i < rounds && !done(); ++i) {
      PumpAll();
    }
  }

  /** A's direct link to B, dialled under a key of its own: the link a key lookup names while it is up. */
  void LinkDirect() {
    ASSERT_TRUE(a->runtime->RegisterEndpoint("b-direct", b->ma).isOk());
    bool up = false;
    a->runtime->EnsureAssociation("b-direct", [&up](pp::amp::LinkRoe done) { up = static_cast<bool>(done); });
    PumpUntil([&] { return up; });
    ASSERT_TRUE(up);
  }

  /** A's carried link to B: a circuit through R, and a link nested over it. */
  void LinkCarried() {
    relay = std::make_unique<CircuitRelayServer>(*r->runtime);
    relay->Start();
    relay->SetServeInbound(true);
    circuits = std::make_unique<CircuitClientCoordinator>(*a->runtime);
    circuits->Start();
    ASSERT_TRUE(a->runtime->RegisterEndpoint("relay", r->ma).isOk());
    ASSERT_TRUE(b->runtime->RegisterEndpoint("relay", r->ma).isOk());
    ASSERT_TRUE(r->runtime->RegisterEndpoint(b->peer_id, b->ma).isOk());
    a->runtime->EnableNestedCarrierAccept(true);
    b->runtime->EnableNestedCarrierAccept(true);
    int ready = 0;
    a->runtime->EnsureAssociation("relay", [&ready](pp::amp::LinkRoe done) { ready += done ? 1 : 0; });
    b->runtime->EnsureAssociation("relay", [&ready](pp::amp::LinkRoe done) { ready += done ? 1 : 0; });
    PumpUntil([&] { return ready == 2; });
    ASSERT_EQ(ready, 2);

    CircuitBridgeTarget target;
    target.target_peer_id = b->peer_id;
    target.target_multiaddr = b->ma;
    target.target_protocol = pp::amp::kAmpCircuitCarrierProtocolId;
    std::optional<CircuitClientCoordinator::BridgeRoe> bridged;
    (void)circuits->StartBridge("relay", target, {}, {},
                                [&bridged](CircuitClientCoordinator::BridgeRoe done) { bridged = std::move(done); });
    PumpUntil([&] { return bridged.has_value(); });
    ASSERT_TRUE(bridged.has_value() && *bridged && (*bridged)->session);
    std::optional<bool> nested;
    a->runtime->EstablishNestedOverCarrier(b->peer_id, (*bridged)->session, true,
                                           [&nested](pp::amp::LinkRoe done) { nested = static_cast<bool>(done); });
    PumpUntil([&] { return nested.has_value(); });
    ASSERT_TRUE(nested.value_or(false));
  }

  /** `node`'s link to `peer` of `kind` (Direct or Carrier), as `node` holds it. */
  static std::optional<pp::amp::LinkHandle> LinkOf(const Node& node, const Node& peer,
                                                   const pp::amp::LinkPathKind kind) {
    for (const pp::amp::LinkSnapshotEx& link : node.runtime->LinksOfPeer(peer.peer_id)) {
      if (link.path_kind == kind) {
        return link.handle;
      }
    }
    return std::nullopt;
  }

  /** B's own signed record, naming `multiaddrs`. */
  PeerRoutingRecord BRecord(const std::vector<std::string>& multiaddrs, const int64_t seq = 1) const {
    PeerRoutingRecord record;
    record.peer_id = b->peer_id;
    record.seq = seq;
    record.ttl_seconds = 3600;
    record.issued_at = static_cast<int64_t>(std::time(nullptr));
    record.multiaddrs = multiaddrs;
    auto signed_record = SignPeerRoutingRecord(record, b->identity.ml_dsa_secret_key);
    EXPECT_TRUE(static_cast<bool>(signed_record));
    return *signed_record;
  }

  /** B STOREs its record at A over B's link of `kind`, and A answers: whether A took it. */
  bool StoreOver(const pp::amp::LinkPathKind kind, const PeerRoutingRecord& record) {
    const std::optional<pp::amp::LinkHandle> link = LinkOf(*b, *a, kind);
    EXPECT_TRUE(link.has_value());
    if (!link) {
      return false;
    }
    common::Object request;
    request.set("op", "store");
    request.set("req_id", "s");
    request.set("version", int64_t{kDhtWireVersion});
    request.set("record", PeerRoutingRecordToObject(record));
    const std::string body = common::DumpJson(request);
    const pp::amp::ChannelPolicy policy = pp::amp::ControlJsonChannelPolicy(std::chrono::seconds(10));
    std::optional<bool> ok;
    b->runtime->OpenChannel(*link, kDhtProtocolId, policy, [&, link](pp::amp::ChannelRoe opened) {
      if (!opened) {
        ok = false;
        return;
      }
      const uint32_t id = *opened;
      b->runtime->AwaitChannelOpen(*link, id, std::chrono::seconds(5), [&, link, id](pp::amp::ChannelOpenRoe acked) {
        if (!acked) {
          ok = false;
          return;
        }
        auto session = b->runtime->BindChannel(*link, id, policy, [&ok](Roe<std::vector<uint8_t>> frame) {
          const auto answer = frame ? common::TryParseObject(std::string(frame->begin(), frame->end())) : std::nullopt;
          ok = answer && answer->getIf<bool>("ok").value_or(false);
          return false;
        });
        if (!session || !session->Send(std::vector<uint8_t>(body.begin(), body.end()))) {
          ok = false;
          return;
        }
        sessions.push_back(session);
      });
    });
    PumpUntil([&] { return ok.has_value(); });
    return ok.value_or(false);
  }

  /** `n` PeerIds (not nodes) in B's bucket of A's table. */
  std::vector<std::string> InBsBucket(const size_t n) const {
    const int index = DhtBucketIndex(table->SelfKey(), *DhtKeyOfPeerId(b->peer_id));
    std::vector<std::string> out;
    static const std::string alphabet = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
    for (int i = 0; out.size() < n && i < 200'000; ++i) {
      std::string id = "QmPad";
      for (int v = i; v > 0 || id.size() == 5; v /= 58) {
        id += alphabet[static_cast<size_t>(v % 58)];
      }
      if (const auto key = DhtKeyOfPeerId(id); key && DhtBucketIndex(table->SelfKey(), *key) == index) {
        out.push_back(id);
      }
    }
    return out;
  }

  /** An address on `network`'s /24 (10.x.y) for a filler `peer_id`. */
  static std::string FillerAt(const uint8_t x, const uint8_t y, const uint8_t host, const std::string& peer_id) {
    return pp::amp::FormatAdpMultiaddr(pp::adp::IpEndpoint::V4(10, x, y, host, 1000), peer_id).valueOr("");
  }
};

// B has a direct link to A and a carried one through R, both up (a key lookup names the direct one). Each STORE is
// counted under the network of the link it came over, by its handle: over the carried link, R's as A reaches it (no
// address of B's there, so B keeps the one it has); over the direct link, B's own again.
TEST(DhtLinkNetworkTest, AStoreIsCountedUnderTheNetworkOfTheLinkItCameOverWithTwoLinksUp) {
  LinkNet net;
  net.LinkCarried();
  net.LinkDirect();
  const auto direct = LinkNet::LinkOf(*net.a, *net.b, pp::amp::LinkPathKind::Direct);
  const auto carried = LinkNet::LinkOf(*net.a, *net.b, pp::amp::LinkPathKind::Carrier);
  ASSERT_TRUE(direct.has_value());
  ASSERT_TRUE(carried.has_value());
  ASSERT_EQ(net.a->runtime->ConnectedLinkFor(net.b->peer_id), direct) << "a key lookup names the direct link";
  const PeerRoutingRecord record = net.BRecord({net.b->ma});

  ASSERT_TRUE(net.StoreOver(pp::amp::LinkPathKind::Direct, record));
  ASSERT_TRUE(net.table->Contains(net.b->peer_id));
  EXPECT_EQ(net.table->Find(net.b->peer_id)->network, LinkNet::kNetB);
  EXPECT_EQ(net.table->Find(net.b->peer_id)->multiaddr, net.b->ma);

  ASSERT_TRUE(net.StoreOver(pp::amp::LinkPathKind::Carrier, record));
  EXPECT_EQ(net.table->Find(net.b->peer_id)->network, LinkNet::kNetR) << "the relay, as A reaches it";
  EXPECT_EQ(net.table->Find(net.b->peer_id)->multiaddr, net.b->ma) << "a carried link names no address of B's";

  ASSERT_TRUE(net.StoreOver(pp::amp::LinkPathKind::Direct, record));
  EXPECT_EQ(net.table->Find(net.b->peer_id)->network, LinkNet::kNetB);
}

// A peer heard only over a carried link has no address of its own there: it is no newcomer.
TEST(DhtLinkNetworkTest, APeerHeardOnlyOverACarriedLinkIsNoEntry) {
  LinkNet net;
  net.LinkCarried();
  ASSERT_TRUE(net.StoreOver(pp::amp::LinkPathKind::Carrier, net.BRecord({net.b->ma})));
  EXPECT_FALSE(net.table->FindKnown(net.b->peer_id).has_value());
}

// A direct entry heard over a carrier is counted under the relay's network: where that network already holds its
// share of the bucket, the entry leaves and a replacement moves in.
TEST(DhtLinkNetworkTest, ADirectEntryHeardOverACarrierLeavesWhenTheRelaysNetworkHoldsItsShare) {
  LinkNet net(3);
  net.LinkCarried();
  net.LinkDirect();
  const PeerRoutingRecord record = net.BRecord({net.b->ma});
  ASSERT_TRUE(net.StoreOver(pp::amp::LinkPathKind::Direct, record));
  ASSERT_TRUE(net.table->Contains(net.b->peer_id));
  const auto fill = net.InBsBucket(3);
  ASSERT_EQ(fill.size(), 3u);
  const int64_t now = net.clock->NowMs();
  ASSERT_EQ(net.table->NoteHeard(fill[0], LinkNet::FillerAt(2, 2, 20, fill[0]), LinkNet::kNetR, now).heard,
            DhtRoutingTable::Heard::Added);
  ASSERT_EQ(net.table->NoteHeard(fill[1], LinkNet::FillerAt(2, 2, 21, fill[1]), LinkNet::kNetR, now).heard,
            DhtRoutingTable::Heard::Added);
  ASSERT_EQ(net.table->NoteHeard(fill[2], LinkNet::FillerAt(9, 9, 9, fill[2]), "ip4:10.9.9", now).heard,
            DhtRoutingTable::Heard::Pending)
      << "the bucket is full";

  ASSERT_TRUE(net.StoreOver(pp::amp::LinkPathKind::Carrier, record));
  EXPECT_FALSE(net.table->FindKnown(net.b->peer_id).has_value()) << "R's network holds its share: B left";
  EXPECT_TRUE(net.table->Contains(fill[2])) << "the replacement moved in";
}

// The reverse: an entry last heard over the carrier, heard directly again, is counted under its own network, and
// leaves where that one holds its share.
TEST(DhtLinkNetworkTest, ACarriedEntryHeardDirectlyLeavesWhenItsOwnNetworkHoldsItsShare) {
  LinkNet net;
  net.LinkCarried();
  net.LinkDirect();
  const PeerRoutingRecord record = net.BRecord({net.b->ma});
  ASSERT_TRUE(net.StoreOver(pp::amp::LinkPathKind::Direct, record));
  ASSERT_TRUE(net.StoreOver(pp::amp::LinkPathKind::Carrier, record));
  ASSERT_EQ(net.table->Find(net.b->peer_id)->network, LinkNet::kNetR);
  const auto fill = net.InBsBucket(2);
  ASSERT_EQ(fill.size(), 2u);
  const int64_t now = net.clock->NowMs();
  ASSERT_EQ(net.table->NoteHeard(fill[0], LinkNet::FillerAt(3, 3, 20, fill[0]), LinkNet::kNetB, now).heard,
            DhtRoutingTable::Heard::Added);
  ASSERT_EQ(net.table->NoteHeard(fill[1], LinkNet::FillerAt(3, 3, 21, fill[1]), LinkNet::kNetB, now).heard,
            DhtRoutingTable::Heard::Added);

  ASSERT_TRUE(net.StoreOver(pp::amp::LinkPathKind::Direct, record));
  EXPECT_FALSE(net.table->FindKnown(net.b->peer_id).has_value()) << "B's own network holds its share: B left";
}

// No network, nothing: a link gone (its handle names none) or no link at all neither admits B nor changes its entry.
TEST(DhtLinkNetworkTest, NoLinkToReadANetworkFromIsNoEntry) {
  LinkNet net;
  net.LinkDirect();
  const auto direct = LinkNet::LinkOf(*net.a, *net.b, pp::amp::LinkPathKind::Direct);
  ASSERT_TRUE(direct.has_value());
  const PeerRoutingRecord record = net.BRecord({net.b->ma});
  EXPECT_EQ(net.client->NoteHeard(net.b->peer_id, pp::amp::LinkHandle{}, record), DhtRoutingTable::Heard::Rejected);
  EXPECT_FALSE(net.table->FindKnown(net.b->peer_id).has_value());
  ASSERT_EQ(net.client->NoteHeard(net.b->peer_id, *direct, record), DhtRoutingTable::Heard::Added);
  const DhtContact before = *net.table->Find(net.b->peer_id);

  (void)net.a->runtime->RequestDropLink("b-direct");
  net.PumpUntil([&] { return !net.a->runtime->SnapshotOf(*direct).has_value(); });
  ASSERT_FALSE(net.a->runtime->SnapshotOf(*direct).has_value());
  net.clock->Advance(1000);
  EXPECT_EQ(net.client->NoteHeard(net.b->peer_id, *direct, record), DhtRoutingTable::Heard::Rejected);
  EXPECT_EQ(net.table->Find(net.b->peer_id)->last_heard_ms, before.last_heard_ms) << "not refreshed";
  EXPECT_EQ(net.client->NoteHeard(net.a->peer_id, *direct, record), DhtRoutingTable::Heard::Rejected);
}

// Another peer's link says nothing of an entry: heard on B's link, an entry for another peer keeps its network and is
// not refreshed.
TEST(DhtLinkNetworkTest, AnotherPeersLinkSaysNothingOfAnEntry) {
  LinkNet net;
  net.LinkDirect();
  const auto direct = LinkNet::LinkOf(*net.a, *net.b, pp::amp::LinkPathKind::Direct);
  ASSERT_TRUE(direct.has_value());
  const auto other = net.InBsBucket(1);
  ASSERT_EQ(other.size(), 1u);
  const std::string network = "ip4:10.9.9";
  ASSERT_EQ(net.table->NoteHeard(other[0], LinkNet::FillerAt(9, 9, 9, other[0]), network, net.clock->NowMs()).heard,
            DhtRoutingTable::Heard::Added);
  const DhtContact before = *net.table->Find(other[0]);
  net.clock->Advance(1000);

  EXPECT_EQ(net.client->NoteHeard(other[0], *direct, net.BRecord({net.b->ma})), DhtRoutingTable::Heard::Rejected);
  EXPECT_EQ(net.table->Find(other[0])->network, network) << "not counted under B's network";
  EXPECT_EQ(net.table->Find(other[0])->last_heard_ms, before.last_heard_ms) << "not refreshed";
}

// A full bucket's quiet oldest is pinged when a newcomer comes: its pong, over the link A dialled it on, counts it
// under that link's network and dials it at that link's address, whatever address it was entered at.
TEST(DhtLinkNetworkTest, TheQuietPingsPongCountsTheEntryUnderItsLinksNetwork) {
  LinkNet net(1);
  const std::string stated =
      pp::amp::FormatAdpMultiaddr(pp::adp::IpEndpoint::V4(10, 99, 9, 9, 1000), net.b->peer_id).valueOr("");
  ASSERT_EQ(net.client->NoteHeard(net.b->peer_id, stated), DhtRoutingTable::Heard::Added);
  ASSERT_EQ(net.table->Find(net.b->peer_id)->network, "ip4:10.99.9");
  ASSERT_TRUE(net.a->runtime->RegisterEndpoint(net.b->peer_id, net.b->ma).isOk()) << "A knows where B is";
  net.clock->Advance(DhtClient::kQuietBeforePingMs + 1000);
  const auto newcomer = net.InBsBucket(1);
  ASSERT_EQ(newcomer.size(), 1u);
  ASSERT_EQ(net.client->NoteHeard(newcomer[0], LinkNet::FillerAt(7, 7, 7, newcomer[0])),
            DhtRoutingTable::Heard::Pending);
  net.PumpUntil([&] { return net.table->Find(net.b->peer_id)->network == LinkNet::kNetB; });
  ASSERT_TRUE(net.table->Contains(net.b->peer_id)) << "it answered: it stays";
  EXPECT_EQ(net.table->Find(net.b->peer_id)->network, LinkNet::kNetB);
  EXPECT_EQ(net.table->Find(net.b->peer_id)->multiaddr, net.b->ma);
  EXPECT_FALSE(net.table->Contains(newcomer[0]));
}

// With no address known for B in the dial book, a link B made to A carries the ping: its pong counts B under that
// link's network, and still nothing is registered.
TEST(DhtLinkNetworkTest, TheQuietPingGoesOverALinkUpWhenNoAddressIsKnown) {
  LinkNet net(1);
  const std::string stated =
      pp::amp::FormatAdpMultiaddr(pp::adp::IpEndpoint::V4(10, 99, 9, 9, 1000), net.b->peer_id).valueOr("");
  ASSERT_EQ(net.client->NoteHeard(net.b->peer_id, stated), DhtRoutingTable::Heard::Added);
  net.clock->Advance(DhtClient::kQuietBeforePingMs + 1000);
  ASSERT_TRUE(net.b->runtime->RegisterEndpoint(net.a->peer_id, net.a->ma).isOk());
  net.b->runtime->EnsureAssociation(net.a->peer_id, [](pp::amp::LinkRoe) {});
  net.PumpUntil([&] { return net.a->runtime->IsConnected(net.b->peer_id); });
  ASSERT_TRUE(net.a->runtime->IsConnected(net.b->peer_id));
  const auto newcomer = net.InBsBucket(1);
  ASSERT_EQ(newcomer.size(), 1u);
  ASSERT_EQ(net.client->NoteHeard(newcomer[0], LinkNet::FillerAt(7, 7, 7, newcomer[0])),
            DhtRoutingTable::Heard::Pending);
  net.PumpUntil([&] { return net.table->Find(net.b->peer_id)->network == LinkNet::kNetB; });
  EXPECT_EQ(net.table->Find(net.b->peer_id)->network, LinkNet::kNetB);
  EXPECT_FALSE(net.a->runtime->PreferredMultiaddr(net.b->peer_id).has_value()) << "nothing registered";
  EXPECT_FALSE(net.table->Contains(newcomer[0]));
}

// B links in to A and STOREs its record: A holds no address for B in its dial book, only the entry's. B goes away with
// its link; once B's bucket is full and B quiet, a newcomer comes: the ping goes to the entry's own address, nobody
// answers there, and B leaves for the newcomer. The address is not left in the dial book.
TEST(DhtLinkNetworkTest, AGoneEntryWithNoAddressInTheDialBookLeavesAtThePing) {
  LinkNet net(1);
  ASSERT_TRUE(net.b->runtime->RegisterEndpoint(net.a->peer_id, net.a->ma).isOk());
  net.b->runtime->EnsureAssociation(net.a->peer_id, [](pp::amp::LinkRoe) {});
  net.PumpUntil([&] { return net.a->runtime->IsConnected(net.b->peer_id); });
  ASSERT_TRUE(net.StoreOver(pp::amp::LinkPathKind::Direct, net.BRecord({net.b->ma})));
  ASSERT_TRUE(net.table->Contains(net.b->peer_id));
  ASSERT_EQ(net.table->Find(net.b->peer_id)->multiaddr, net.b->ma);
  ASSERT_FALSE(net.a->runtime->PreferredMultiaddr(net.b->peer_id).has_value()) << "a STORE registers nothing";

  net.gone = net.b;
  (void)net.a->runtime->RequestDropLink(net.b->peer_id);
  net.PumpUntil([&] { return !net.a->runtime->IsConnected(net.b->peer_id); });
  ASSERT_FALSE(net.a->runtime->IsConnected(net.b->peer_id));
  net.clock->Advance(DhtClient::kQuietBeforePingMs + 1000);
  const auto newcomer = net.InBsBucket(1);
  ASSERT_EQ(newcomer.size(), 1u);
  ASSERT_EQ(net.client->NoteHeard(newcomer[0], LinkNet::FillerAt(7, 7, 7, newcomer[0])),
            DhtRoutingTable::Heard::Pending);
  net.PumpUntil([&] { return !net.table->Contains(net.b->peer_id); }, 8000);
  EXPECT_FALSE(net.table->Contains(net.b->peer_id)) << "nobody answered at its address: it left";
  EXPECT_TRUE(net.table->Contains(newcomer[0])) << "the newcomer moved in";
  EXPECT_FALSE(net.a->runtime->PreferredMultiaddr(net.b->peer_id).has_value()) << "the dial book is as it was";
}

// The same entry, its link dropped but B still there: the ping dials the entry's own address, B answers, and it stays,
// heard over the link the ping made; the address it was dialled at stays in the book, as a walk's answered ask's does.
TEST(DhtLinkNetworkTest, AQuietEntryWithNoAddressInTheDialBookAnswersThePingAtItsOwnAddress) {
  LinkNet net(1);
  ASSERT_TRUE(net.b->runtime->RegisterEndpoint(net.a->peer_id, net.a->ma).isOk());
  net.b->runtime->EnsureAssociation(net.a->peer_id, [](pp::amp::LinkRoe) {});
  net.PumpUntil([&] { return net.a->runtime->IsConnected(net.b->peer_id); });
  ASSERT_TRUE(net.StoreOver(pp::amp::LinkPathKind::Direct, net.BRecord({net.b->ma})));
  ASSERT_FALSE(net.a->runtime->PreferredMultiaddr(net.b->peer_id).has_value());
  (void)net.a->runtime->RequestDropLink(net.b->peer_id);
  net.PumpUntil([&] { return !net.a->runtime->IsConnected(net.b->peer_id); });
  ASSERT_FALSE(net.a->runtime->IsConnected(net.b->peer_id));
  net.clock->Advance(DhtClient::kQuietBeforePingMs + 1000);
  const int64_t quiet_since = net.table->Find(net.b->peer_id)->last_heard_ms;
  const auto newcomer = net.InBsBucket(1);
  ASSERT_EQ(newcomer.size(), 1u);
  ASSERT_EQ(net.client->NoteHeard(newcomer[0], LinkNet::FillerAt(7, 7, 7, newcomer[0])),
            DhtRoutingTable::Heard::Pending);
  net.PumpUntil(
      [&] {
        const std::optional<DhtContact> entry = net.table->Find(net.b->peer_id);
        return !entry || entry->last_heard_ms != quiet_since;
      },
      8000);
  ASSERT_TRUE(net.table->Contains(net.b->peer_id)) << "it answered: it stays";
  EXPECT_GT(net.table->Find(net.b->peer_id)->last_heard_ms, quiet_since) << "heard from";
  EXPECT_FALSE(net.table->Contains(newcomer[0]));
  EXPECT_EQ(net.a->runtime->PreferredMultiaddr(net.b->peer_id).value_or(""), net.b->ma);
}

} // namespace
} // namespace pp::mesh
