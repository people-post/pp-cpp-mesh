// GCC 13 (Ubuntu 24.04's) reads the error string of a MeshHost::DirectoryNodesRoe, moved into an optional by these tests'
// list callbacks, as maybe-uninitialized inside libstdc++ — a false positive (clang, GCC 12 and 14 are clean). Before the
// includes: the warning is reported at a header's line.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif

#include "amp/L1/Clock.h"
#include "mesh/host/MeshHostInternal.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "common/ValueJson.h"
#include "crypto/MlDsa.h"
#include "crypto/PeerId.h"
#include "mesh/host/MeshHost.h"
#include "mesh/testing/host_testing.h"
#include "mesh/testing/lane_held.h"
#include "mesh/testing/mesh_harness_support.h"

#include "mesh/reachability/AmpObservedAddrs.h"
#include "mesh/types/DialWorthyMultiaddrs.h"
#include "mesh/host/MeshPorts.h"
#include <gtest/gtest.h>

#include <algorithm>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// The host methods: what a host reads and sets on MeshHost — the pointers are the mesh's own
// since v12. Each answers safely while Amp is down.

namespace pp::mesh {
namespace {

std::unique_ptr<pp::amp::AmpStack> MakeStack(const std::shared_ptr<pp::adp::Clock>& clock,
                                             const std::shared_ptr<pp::adp::DatagramIo>& io, std::string* peer_id_out,
                                             pp::amp::MshIdentity* identity_out = nullptr) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  if (!keys) {
    return nullptr;
  }
  pp::amp::MshIdentity identity;
  identity.ml_dsa_secret_key = std::move(keys->secret_key);
  identity.ml_dsa_public_key = std::move(keys->public_key);
  auto peer_id = crypto::PeerIdFromMlDsaPublicKey(identity.ml_dsa_public_key);
  if (!peer_id) {
    return nullptr;
  }
  *peer_id_out = *peer_id;
  if (identity_out) {
    *identity_out = identity;
  }
  pp::amp::AmpStack::Config cfg;
  cfg.identity = std::move(identity);
  cfg.local_peer_id = *peer_id;
  cfg.link_config = pp::mesh::test::AmpMeshTestLinkConfig();
  auto stack = pp::amp::AmpStack::Create(io, clock, cfg);
  return stack ? std::move(*stack) : nullptr;
}

/** Two manually driven hosts on one in-memory network. */
struct TwoHosts {
  std::shared_ptr<pp::adp::VirtualClock> clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub = pp::adp::MemoryDatagramIo::MakeHub();
  MeshHost a{MeshExecutors{}, MetricsRegistry::Global()};
  MeshHost b{MeshExecutors{}, MetricsRegistry::Global()};
  std::string peer_a;
  std::string peer_b;
  std::string ma_a;
  std::string ma_b;
  pp::amp::MshIdentity id_a;
  pp::amp::MshIdentity id_b;

  bool Attach() {
    const auto addr_a = pp::adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
    const auto addr_b = pp::adp::IpEndpoint::V4(10, 0, 0, 2, 1000);
    auto stack_a = MakeStack(clock, std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_a), &peer_a, &id_a);
    auto stack_b = MakeStack(clock, std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_b), &peer_b, &id_b);
    if (!stack_a || !stack_b) {
      return false;
    }
    auto ma = pp::amp::FormatAdpMultiaddr(addr_a, peer_a);
    auto mb = pp::amp::FormatAdpMultiaddr(addr_b, peer_b);
    if (!ma || !mb) {
      return false;
    }
    ma_a = *ma;
    ma_b = *mb;
    stack_a->Runtime().SetAcceptInbound(true);
    stack_b->Runtime().SetAcceptInbound(true); // b takes a's dial (Start does this; a bare attach does not)
    return MeshHostInternal::AttachAmpStack(a, std::move(stack_a), ma_a) &&
           MeshHostInternal::AttachAmpStack(b, std::move(stack_b), ma_b);
  }

  void RunUntil(const std::function<bool()>& done, const int rounds = 2000) {
    for (int i = 0; i < rounds && !done(); ++i) {
      a.Tick();
      b.Tick();
      clock->Advance(10);
    }
  }
};

TEST(MeshHostMethodsTest, WhileAmpIsDownEachAnswersSafely) {
  MeshHost host{MeshExecutors{}, MetricsRegistry::Global()};
  EXPECT_TRUE(host.LocalPeerId().empty());
  EXPECT_FALSE(host.RegisterEndpoint("b", "/ip4/10.0.0.2/udp/1000/amp/x").isOk());
  EXPECT_FALSE(host.RemoteCapability("QmB").has_value());
  EXPECT_EQ(host.AddLinkEventListener([](const pp::amp::LinkEvent&) {}), pp::amp::LinkEventListenerId{});
  const MeshServing serving = host.Serving();
  EXPECT_FALSE(serving.circuit_relay || serving.media_relay || serving.dht || serving.directory);
  EXPECT_FALSE(host.SetCircuitRelayServeInbound(true));
  EXPECT_FALSE(host.SetMediaRelayServeInbound(true));
  EXPECT_FALSE(host.SetCircuitRelayAdmission({}));
  EXPECT_FALSE(host.SetMediaRelayAdmission({}));
  EXPECT_FALSE(host.SetDirectoryNodes({}));
  EXPECT_EQ(host.DhtOpsStatusJson(), "{}");
  EXPECT_FALSE(host.OperatorSnapshot().running);
  EXPECT_FALSE(host.AmpGuest().has_value());
  // v11.3.
  EXPECT_TRUE(host.DhtNodes().empty());
  std::optional<MeshHost::DirectoryNodesRoe> listed;
  host.ListDirectoryNodes([&listed](MeshHost::DirectoryNodesRoe r) { listed = std::move(r); });
  ASSERT_TRUE(listed.has_value()) << "answered at once";
  ASSERT_FALSE(*listed);
  EXPECT_EQ(listed->error().GetCode(), AmpDirectoryProtocol::Err::NotStarted);
  const auto observer = host.AddSlowTurnObserver(std::chrono::milliseconds(50), [](const MeshHost::SlowTurn&) {});
  EXPECT_NE(observer, 0u) << "kept for when Amp starts";
  host.RemoveSlowTurnObserver(observer);
  host.RemoveSlowTurnObserver(12345); // unknown: nothing
}

TEST(MeshHostMethodsTest, TheWireVersionsAreThisBuildsConstants) {
  const MeshWireVersions v = MeshHost::WireVersions();
  EXPECT_EQ(v.amp_wire, pp::adp::kWireVersion);
  EXPECT_GT(v.msh, 0);
  EXPECT_GT(v.dht, 0);
  EXPECT_GT(v.directory, 0);
  EXPECT_GT(v.circuit_relay, 0);
  EXPECT_GT(v.media_relay, 0);
  EXPECT_GT(v.dial_back, 0);
  EXPECT_GT(v.punch, 0);
}

TEST(MeshHostMethodsTest, AConnectedPeerShowsInTheMethodsAndTheSnapshot) {
  ASSERT_GE(sodium_init(), 0);
  TwoHosts h;
  ASSERT_TRUE(h.Attach());
  EXPECT_EQ(h.a.LocalPeerId(), h.peer_a);
  h.b.SetAdvertisedNodeInfo("9.8.7");

  auto ups = std::make_shared<int>(0);
  const auto listener = h.a.AddLinkEventListener([ups](const pp::amp::LinkEvent&) { ++*ups; });
  EXPECT_NE(listener, pp::amp::LinkEventListenerId{});

  ASSERT_TRUE(h.a.RegisterEndpoint("b", h.ma_b).isOk());
  auto connected = std::make_shared<bool>(false);
  MeshHostInternal::Amp(h.a)->Runtime().EnsureAssociation("b",
                                                          [connected](pp::amp::LinkRoe r) { *connected = r.isOk(); });
  h.RunUntil([&] { return *connected && h.a.RemoteCapability(h.peer_b).has_value(); });
  ASSERT_TRUE(*connected);
  EXPECT_GT(*ups, 0) << "told of the link";
  const auto capability = h.a.RemoteCapability(h.peer_b);
  ASSERT_TRUE(capability.has_value());
  EXPECT_EQ(capability->node_version, "9.8.7");

  const MeshOperatorSnapshot first = h.a.OperatorSnapshot(); // asks the lane for a count
  EXPECT_TRUE(first.running);
  EXPECT_EQ(first.local_peer_id, h.peer_a);
  EXPECT_EQ(first.links, 1u);
  EXPECT_GT(first.datagrams.rx_datagrams, 0u);
  EXPECT_GT(first.traffic.Of(pp::amp::TrafficClass::Control).frames, 0u) << "the capability offer, by class";
  h.RunUntil([] { return false; }, 2);
  const MeshOperatorSnapshot second = h.a.OperatorSnapshot();
  EXPECT_FALSE(second.open_channels_by_protocol.empty()) << "the capability channel, counted on the lane";

  h.a.RemoveLinkEventListener(listener);
  h.a.Stop();
  h.b.Stop();
}

// The guest view: a library hosted on the mesh — a ledger in a serving node — serves and opens through it,
// with no Amp(). A's guest opens B's guest's protocol by B's dial key.
TEST(MeshHostMethodsTest, AHostedLibraryServesAndOpensThroughTheGuest) {
  TwoHosts h;
  ASSERT_TRUE(h.Attach());
  auto guest_a = h.a.AmpGuest();
  auto guest_b = h.b.AmpGuest();
  ASSERT_TRUE(guest_a && guest_b);
  EXPECT_EQ(guest_a->LocalPeerId(), h.peer_a);

  auto served = guest_b->Port("/test/guest/1", pp::amp::ControlJsonChannelPolicy());
  auto took = std::make_shared<int>(0);
  ASSERT_TRUE(served->Serve([took](pp::amp::PortChannel ch) {
    ++*took;
    ch.session->SetFrameHandler([](pp::Roe<std::vector<uint8_t>>) { return true; });
  }));
  ASSERT_TRUE(guest_a->RegisterEndpoint("b", h.ma_b).isOk());
  auto port = guest_a->Port("/test/guest/1", pp::amp::ControlJsonChannelPolicy());
  auto opened = std::make_shared<std::optional<pp::amp::PortOpenRoe>>();
  port->Open("b", std::chrono::seconds(10), {}, [opened](pp::amp::PortOpenRoe r) { *opened = std::move(r); });
  h.RunUntil([&] { return opened->has_value() && *took > 0; });
  ASSERT_TRUE(opened->has_value());
  ASSERT_TRUE((*opened)->isOk()) << (*opened)->error().message;
  EXPECT_EQ((*opened)->value().peer_id, h.peer_b);
  EXPECT_EQ(*took, 1);
  EXPECT_EQ(guest_a->CountLinks(), 1u);

  port.reset();
  served.reset();
  h.a.Stop();
  h.b.Stop();
}

// The directory by request (v11.3): B serves the list it was given; A lists the nodes through the host, the Amp twin of
// the relay's phone book. (A host's own row, pulled at each request, is the next test's.)
TEST(MeshHostMethodsTest, TheDirectoryServesItsListAndListsThroughTheHost) {
  TwoHosts h;
  ASSERT_TRUE(h.Attach());
  AmpDirectoryProtocolConfig served;
  served.local_peer_id = h.peer_b;
  h.b.ConfigureAmpDirectory(served);
  h.b.RefreshAmpDirectoryHosting(true); // it serves the directory (MB006: a host builds the servers it serves)
  MeshNodeHit node;
  node.account_id = "account:node-b";
  node.entity_kind = "mesh_node";
  ASSERT_TRUE(h.b.SetDirectoryNodes({node}));
  ASSERT_TRUE(h.a.RegisterEndpoint("b", h.ma_b).isOk());
  AmpDirectoryProtocolConfig client;
  client.local_peer_id = h.peer_a;
  client.query_peer_keys = {"b"};
  h.a.ConfigureAmpDirectory(client);

  auto listed = std::make_shared<std::optional<MeshHost::DirectoryNodesRoe>>();
  h.a.ListDirectoryNodes([listed](MeshHost::DirectoryNodesRoe r) { *listed = std::move(r); });
  h.RunUntil([&] { return listed->has_value(); });
  ASSERT_TRUE(listed->has_value());
  ASSERT_TRUE(**listed) << (*listed)->error().message;
  ASSERT_EQ((*listed)->value().size(), 1u);
  EXPECT_EQ((*listed)->value().front().account_id, "account:node-b");
  h.a.Stop();
  h.b.Stop();
}

// The mesh's bootstrap (MB001, MB002): A knows B only as a directory row; the mesh registers B's endpoint, derives the
// directory's query peers from it, and lists B's directory — which serves B's own row, assembled with its PeerId and
// addresses at the request, then the rows B knows (but A's own).
TEST(MeshHostMethodsTest, TheMeshFindsItsQueryPeersAndServesAHostsOwnRow) {
  TwoHosts h;
  ASSERT_TRUE(h.Attach());
  AmpDirectoryProtocolConfig served;
  served.local_peer_id = h.peer_b;
  h.b.ConfigureAmpDirectory(served);
  h.b.RefreshAmpDirectoryHosting(true); // it serves the directory (MB006: a host builds the servers it serves)
  MeshOwnRow own;
  own.account_id = "account:node-b";
  own.node_version = "13.9.0";
  own.capabilities.dht = true;
  MeshDirectoryNode known;
  known.peer_id = "12D3KooWKnownToB";
  known.account_id = "account:known";
  known.multiaddrs = {"/ip4/54.0.0.7/udp/443/adp/2/p2p/12D3KooWKnownToB"};
  MeshDirectoryNode self_row;
  self_row.peer_id = h.peer_b; // B in its own directory: served once, as its own row
  self_row.multiaddrs = {h.ma_b};
  h.b.SetDirectoryRows({known, self_row});
  h.b.SetOwnDirectoryRow(own, /*serve_known_rows=*/true);
  const auto b_row = h.b.OwnDirectoryRow();
  ASSERT_TRUE(b_row.has_value());
  ASSERT_EQ(b_row->endpoints.size(), 1u);
  EXPECT_EQ(b_row->endpoints[0].peer_id, h.peer_b);
  // Its addresses: usable and dial-worthy, never a wildcard bind (which ones depends on this machine's interfaces).
  const auto addresses = h.b.AdvertisedAddresses();
  EXPECT_EQ(b_row->endpoints[0].multiaddrs, addresses);
  ASSERT_FALSE(addresses.empty());
  for (const std::string& ma : addresses) {
    EXPECT_TRUE(IsUsableAdpListen(ma)) << ma;
    EXPECT_EQ(PeerIdFromAdpMultiaddr(ma), std::optional<std::string>(h.peer_b)) << ma;
  }
  EXPECT_EQ(DialWorthyMultiaddrs(addresses), addresses);

  MeshDirectoryNode b_as_row;
  b_as_row.peer_id = h.peer_b;
  b_as_row.multiaddrs = {h.ma_b};
  h.a.SetDirectoryRows({b_as_row});
  EXPECT_TRUE(h.a.EffectiveSeeds().empty()) << "a row without ads offers nothing";
  EXPECT_TRUE(h.a.QueryPeerKeys().empty());
  b_as_row.circuit_relay = true;
  b_as_row.dht = true;
  h.a.SetDirectoryRows({b_as_row});
  ASSERT_EQ(h.a.EffectiveSeeds().size(), 1u);
  EXPECT_EQ(h.a.EffectiveSeeds()[0].origin, MeshSeedOrigin::DirectoryNode);
  EXPECT_EQ(h.a.QueryPeerKeys(), (std::vector<std::string>{h.peer_b}));
  EXPECT_TRUE(h.a.DirectoryQueryPeerKeys().empty()) << "no row says it serves the directory";
  {
    // An app's configured directory provider: asked for the directory.
    const MeshRegistration provider = h.a.AddQueryPeers({h.peer_b}, MeshQueryPeerRank::BeforeDerived);
    EXPECT_EQ(h.a.DirectoryQueryPeerKeys(), (std::vector<std::string>{h.peer_b}));
    AmpDirectoryProtocolConfig client;
    client.local_peer_id = h.peer_a; // no query peers of its own: the mesh's
    h.a.ConfigureAmpDirectory(client);

    auto listed = std::make_shared<std::optional<MeshHost::DirectoryNodesRoe>>();
    h.a.ListDirectoryNodes([listed](MeshHost::DirectoryNodesRoe r) { *listed = std::move(r); });
    h.RunUntil([&] { return listed->has_value(); });
    ASSERT_TRUE(listed->has_value());
    ASSERT_TRUE(**listed) << (*listed)->error().message;
    const auto& nodes = (*listed)->value();
    ASSERT_EQ(nodes.size(), 2u);
    EXPECT_EQ(nodes[0].account_id, "account:node-b");
    EXPECT_EQ(nodes[0].node_version, "13.9.0");
    EXPECT_TRUE(nodes[0].capabilities.dht);
    EXPECT_EQ(nodes[1].account_id, "account:known");
  }

  // A host's own query peers, ranked before the derived ones while their registration lasts.
  {
    const MeshRegistration providers = h.a.AddQueryPeers({"provider-key"}, MeshQueryPeerRank::BeforeDerived);
    EXPECT_EQ(h.a.QueryPeerKeys(), (std::vector<std::string>{"provider-key", h.peer_b}));
  }
  EXPECT_EQ(h.a.QueryPeerKeys(), (std::vector<std::string>{h.peer_b}));
  h.a.Stop();
  h.b.Stop();
}

// A host that asks nobody it did not name (v14.6.0; since v16.0.0 a set list): a set, empty list is none, whatever the
// mesh would derive; a set list is exactly that list.
TEST(MeshHostMethodsTest, ASetEmptyListAsksNobody) {
  TwoHosts h;
  ASSERT_TRUE(h.Attach());
  AmpDirectoryProtocolConfig served;
  served.local_peer_id = h.peer_b;
  h.b.ConfigureAmpDirectory(served);
  h.b.RefreshAmpDirectoryHosting(true);
  MeshOwnRow own;
  own.account_id = "account:node-b";
  h.b.SetOwnDirectoryRow(own, /*serve_known_rows=*/false);

  const MeshRegistration provider = h.a.AddQueryPeers({h.peer_b}, MeshQueryPeerRank::BeforeDerived);
  ASSERT_EQ(h.a.DirectoryQueryPeerKeys(), (std::vector<std::string>{h.peer_b})) << "what the mesh would derive";
  const auto list = [&h]() {
    auto listed = std::make_shared<std::optional<MeshHost::DirectoryNodesRoe>>();
    h.a.ListDirectoryNodes([listed](MeshHost::DirectoryNodesRoe r) { *listed = std::move(r); });
    h.RunUntil([&] { return listed->has_value(); });
    EXPECT_TRUE(listed->has_value());
    return listed->has_value() && static_cast<bool>(**listed);
  };

  AmpDirectoryProtocolConfig none;
  none.local_peer_id = h.peer_a;
  none.query_peer_keys = std::vector<std::string>{};
  h.a.ConfigureAmpDirectory(none);
  EXPECT_FALSE(list()) << "nobody to ask";
  MeshDirectoryNode b_row;
  b_row.peer_id = h.peer_b;
  b_row.multiaddrs = {h.ma_b};
  b_row.circuit_relay = true;
  b_row.dht = true;
  h.a.SetDirectoryRows({b_row});
  EXPECT_FALSE(list()) << "still nobody: rows and seeds changing derive nothing";

  AmpDirectoryProtocolConfig named;
  named.local_peer_id = h.peer_a;
  named.query_peer_keys = {h.peer_b};
  h.a.ConfigureAmpDirectory(named);
  EXPECT_TRUE(list()) << "exactly the list it named";

  // Who each talked to (v14.6.0): A asked B for the directory over a link A opened; B saw A open it.
  h.RunUntil([&] { return !h.b.Parties().empty(); });
  const auto a_parties = h.a.Parties();
  const auto b_party = std::ranges::find(a_parties, h.peer_b, &MeshParty::peer_id);
  ASSERT_NE(b_party, a_parties.end());
  EXPECT_GE(b_party->links_opened_by_us, 1u);
  EXPECT_GE(b_party->asked.count("directory"), 1u);
  const auto b_parties = h.b.Parties();
  const auto a_party = std::ranges::find(b_parties, h.peer_a, &MeshParty::peer_id);
  ASSERT_NE(a_party, b_parties.end());
  EXPECT_GE(a_party->links_opened_by_them, 1u);
  EXPECT_GE(a_party->opened.count(kDirectoryProtocolId), 1u);
  EXPECT_NE(h.a.PartiesJson().find("\"directory\""), std::string::npos) << h.a.PartiesJson();
  h.a.Stop();
  h.b.Stop();
}

// App protocols by owner (MB003): each service's registration adds its own to the advertisement, and taking one back
// leaves the others'.
TEST(MeshHostMethodsTest, EachOwnerAdvertisesItsOwnProtocols) {
  TwoHosts h;
  ASSERT_TRUE(h.Attach());
  const auto advertised = [&h] { return MeshHostInternal::Amp(h.a)->Runtime().LocalCapability().protocols; };
  const auto has = [&](const std::string& id) {
    const auto protocols = advertised();
    return std::find(protocols.begin(), protocols.end(), id) != protocols.end();
  };
  MeshRegistration ledger = h.a.AdvertiseProtocols({"/test/ledger/1", "/test/shared/1"});
  MeshRegistration relay = h.a.AdvertiseProtocols({"/test/relay/1", "/test/shared/1"});
  EXPECT_TRUE(has("/test/ledger/1") && has("/test/relay/1") && has("/test/shared/1"));
  ledger.Release();
  EXPECT_FALSE(has("/test/ledger/1"));
  EXPECT_TRUE(has("/test/shared/1")) << "the relay still holds it";
  relay.Release();
  EXPECT_FALSE(has("/test/shared/1"));
  EXPECT_TRUE(has(kAmpPunchProtocolId)) << "the mesh's own stay";
  EXPECT_FALSE(has(kDialBackProtocolId)) << "a device answers no dial-back probes (MB006)";
  h.a.Stop();
  h.b.Stop();
}

// The DHT's records through the host (v11.3; what a product read through AmpDht()->SnapshotRecords): B publishes
// itself at A, a participant, and A's DhtNodes holds B's record.
TEST(MeshHostMethodsTest, DhtNodesHoldsTheRecordsThisNodeStores) {
  TwoHosts h;
  ASSERT_TRUE(h.Attach());
  const auto configure = [](MeshHost& host, const std::string& peer_id, const std::string& ma,
                            const pp::amp::MshIdentity& identity, std::vector<std::string> query) {
    AmpDhtProtocolConfig config;
    config.local_peer_id = peer_id;
    config.listen_multiaddrs = {ma};
    config.current_listen_multiaddrs = [ma]() { return std::vector<std::string>{ma}; };
    config.device_signing_secret = identity.ml_dsa_secret_key;
    config.device_signing_public = identity.ml_dsa_public_key;
    config.query_peer_keys = std::move(query);
    config.participate = true;
    host.ConfigureAmpDht(std::move(config));
  };
  configure(h.a, h.peer_a, h.ma_a, h.id_a, {});
  ASSERT_TRUE(h.b.RegisterEndpoint("a", h.ma_a).isOk());
  configure(h.b, h.peer_b, h.ma_b, h.id_b, {"a"});
  const auto holds_b = [&]() {
    for (const PeerRoutingRecord& record : h.a.DhtNodes()) {
      if (record.peer_id == h.peer_b) {
        return !record.multiaddrs.empty();
      }
    }
    return false;
  };
  h.RunUntil(holds_b);
  EXPECT_TRUE(holds_b()) << "A stored B's record";
  h.a.Stop();
  h.b.Stop();
  EXPECT_TRUE(h.a.DhtNodes().empty()) << "Amp down: none";
}

// v13.10: with no addresses of its own, a host's DHT record publishes what its directory row does — AdvertisedAddresses,
// read at the publish.
TEST(MeshHostMethodsTest, TheDhtRecordPublishesTheAdvertisedAddresses) {
  TwoHosts h;
  ASSERT_TRUE(h.Attach());
  const auto configure = [](MeshHost& host, const std::string& peer_id, const pp::amp::MshIdentity& identity,
                            std::vector<std::string> query) {
    AmpDhtProtocolConfig config; // no listen addresses: the mesh's
    config.local_peer_id = peer_id;
    config.device_signing_secret = identity.ml_dsa_secret_key;
    config.device_signing_public = identity.ml_dsa_public_key;
    config.query_peer_keys = std::move(query);
    config.participate = true;
    host.ConfigureAmpDht(std::move(config));
  };
  configure(h.a, h.peer_a, h.id_a, {});
  ASSERT_TRUE(h.b.RegisterEndpoint("a", h.ma_a).isOk());
  configure(h.b, h.peer_b, h.id_b, {"a"});
  const auto b_record = [&]() -> std::optional<PeerRoutingRecord> {
    for (const PeerRoutingRecord& record : h.a.DhtNodes()) {
      if (record.peer_id == h.peer_b) {
        return record;
      }
    }
    return std::nullopt;
  };
  h.RunUntil([&] { return b_record().has_value(); });
  const auto record = b_record();
  ASSERT_TRUE(record.has_value());
  const auto advertised = h.b.AdvertisedAddresses();
  ASSERT_FALSE(advertised.empty());
  EXPECT_EQ(record->multiaddrs, advertised) << "the row's list (which depends on this machine's interfaces)";
  h.a.Stop();
  h.b.Stop();
}

// The slow-turn observers (v11.3): the host owns Amp's one reporter and tells each observer the turns that reached its
// threshold. One added while Amp is down applies when it starts, and keeps applying after a stop and a new start.
TEST(MeshHostMethodsTest, SlowTurnObserversFanOutAndSurviveARestart) {
  struct Seen {
    std::mutex mu;
    int low = 0;
    int high = 0;
    std::string what;
  };
  auto seen = std::make_shared<Seen>();
  MeshHost host{MeshExecutors{}, MetricsRegistry::Global()};
  const auto low = host.AddSlowTurnObserver(std::chrono::milliseconds(20), [seen](const MeshHost::SlowTurn& turn) {
    std::lock_guard lock(seen->mu);
    ++seen->low;
    seen->what = turn.slowest_part;
  });
  const auto high = host.AddSlowTurnObserver(std::chrono::milliseconds(10'000), [seen](const MeshHost::SlowTurn&) {
    std::lock_guard lock(seen->mu);
    ++seen->high;
  });

  auto clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  auto hub = pp::adp::MemoryDatagramIo::MakeHub();
  const auto attach = [&]() {
    std::string peer_id;
    auto stack = MakeStack(
        clock, std::make_shared<pp::adp::MemoryDatagramIo>(hub, pp::adp::IpEndpoint::V4(10, 0, 0, 1, 1000)), &peer_id);
    ASSERT_NE(stack, nullptr);
    ASSERT_TRUE(MeshHostInternal::AttachAmpStack(host, std::move(stack)).isOk());
  };
  const auto slow_turn = [&]() {
    host.IoLane()->Post([]() { std::this_thread::sleep_for(std::chrono::milliseconds(30)); });
    host.Tick();
  };
  const auto low_count = [&]() {
    std::lock_guard lock(seen->mu);
    return seen->low;
  };

  attach();
  slow_turn();
  EXPECT_EQ(low_count(), 1) << "added before Amp started: applied when it did";
  {
    std::lock_guard lock(seen->mu);
    EXPECT_EQ(seen->what, std::string("posted task"));
    EXPECT_EQ(seen->high, 0) << "below its threshold";
  }
  host.Tick();
  EXPECT_EQ(low_count(), 1) << "a quick turn is nobody's";

  host.Stop();
  attach(); // a new Amp stack: the observers carry over
  slow_turn();
  EXPECT_EQ(low_count(), 2) << "survived the restart";

  host.RemoveSlowTurnObserver(low);
  slow_turn();
  EXPECT_EQ(low_count(), 2) << "removed: told no more";
  host.RemoveSlowTurnObserver(high);
  host.Stop();
}

// The lane's turn budget by role (v11.3; an app set 10 ms itself before): a phone's and a desktop's lane yields after
// 10 ms of posted tasks, a serving node's too. Seen in Amp's count of turns that stopped at the budget.
TEST(MeshHostMethodsTest, TheLanesTurnBudgetFollowsTheRoleAndItsLimits) {
  EXPECT_EQ(PresetFor(MeshRole::Phone).turn_budget, std::chrono::milliseconds(10));
  EXPECT_EQ(PresetFor(MeshRole::Desktop).turn_budget, std::chrono::milliseconds(10));
  EXPECT_EQ(PresetFor(MeshRole::ServingNode).turn_budget, std::chrono::milliseconds(10));

  const auto over_budget = [](MeshRole role, MeshLimits limits = {}) -> uint64_t {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    EXPECT_TRUE(keys);
    MeshHost host{MeshExecutors{}, MetricsRegistry::Global()};
    MeshHostConfig config;
    config.mesh_enabled = true;
    config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
    config.host.device_ml_dsa_public_key = std::move(keys->public_key);
    config.role = role;
    config.limits = limits;
    EXPECT_TRUE(host.Start(config).isOk());
    // A burst on the lane: six tasks of 15 ms, posted together.
    auto ran = std::make_shared<std::atomic<int>>(0);
    for (int i = 0; i < 6; ++i) {
      host.IoLane()->Post([ran]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        ++*ran;
      });
    }
    for (int i = 0; i < 200 && ran->load() < 6; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(ran->load(), 6);
    const uint64_t over = MeshHostInternal::Amp(host)->Runtime().TurnsOverBudget();
    host.Stop();
    return over;
  };
  EXPECT_GT(over_budget(MeshRole::Phone), 0u) << "a phone's lane yields to the socket mid-burst";
  EXPECT_GT(over_budget(MeshRole::Desktop), 0u);
  EXPECT_GT(over_budget(MeshRole::ServingNode), 0u);
  EXPECT_EQ(over_budget(MeshRole::ServingNode, MeshLimits{.turn_budget = std::chrono::microseconds(0)}), 0u)
      << "the configuration turns it off";
}

// The configuration overrides the role's preset field by field (MeshLimits, v12); the host and the operator snapshot
// say what it runs with, every field set; a configuration Amp refuses fails the start before the socket is bound.
TEST(MeshHostMethodsTest, TheConfigurationOverridesThePresetAndTheSnapshotSaysTheLimits) {
  const auto start = [](MeshHost& host, MeshLimits limits) {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    EXPECT_TRUE(keys);
    MeshHostConfig config;
    config.mesh_enabled = true;
    config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
    config.host.device_ml_dsa_public_key = std::move(keys->public_key);
    config.role = MeshRole::Desktop;
    config.limits = limits;
    return host.Start(config);
  };

  MeshHost tuned{MeshExecutors{}, MetricsRegistry::Global()};
  ASSERT_TRUE(start(tuned, MeshLimits{.opens = 7,
                                      .min_rekey_interval = std::chrono::seconds(30),
                                      .unanswered_send_window = std::chrono::seconds(20)})
                  .isOk());
  const MeshLimits limits = tuned.OperatorSnapshot().limits;
  EXPECT_EQ(limits.opens, 7u);
  EXPECT_EQ(limits.min_rekey_interval, std::chrono::seconds(30));
  EXPECT_EQ(limits.unanswered_send_window, std::chrono::seconds(20));
  EXPECT_EQ(limits.per_source, PresetFor(MeshRole::Desktop).per_source) << "an unset field keeps the role's";
  EXPECT_EQ(limits.turn_budget, PresetFor(MeshRole::Desktop).turn_budget);
  EXPECT_EQ(tuned.Limits().opens, 7u);
  tuned.Stop();

  MeshHost refused{MeshExecutors{}, MetricsRegistry::Global()};
  const auto started = start(refused, MeshLimits{.max_sources = 0}); // a per-source budget with no source counted
  EXPECT_FALSE(started.isOk());
  EXPECT_FALSE(refused.OperatorSnapshot().running);
}

// The role is said, never inferred (v12): a host runs as its role; one that serves others must say ServingNode — Start
// refuses a Phone or Desktop that serves, naming the services. Started on a real socket, as a product starts one.
TEST(MeshHostMethodsTest, AHostRunsAsItsRoleAndAServingHostMustSaySo) {
  const auto start = [](MeshHost& host, MeshRole role, MeshServing services) {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    EXPECT_TRUE(keys);
    MeshHostConfig config;
    config.mesh_enabled = true;
    config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
    config.host.device_ml_dsa_public_key = std::move(keys->public_key);
    config.role = role;
    config.services = services;
    return host.Start(config);
  };

  // What it advertises: a host serves the protocols it built servers for (MB006).
  const auto advertises = [](MeshHost& host, const std::string& id) {
    const auto protocols = MeshHostInternal::Amp(host)->Runtime().LocalCapability().protocols;
    return std::find(protocols.begin(), protocols.end(), id) != protocols.end();
  };

  MeshHost phone{MeshExecutors{}, MetricsRegistry::Global()};
  ASSERT_TRUE(start(phone, MeshRole::Phone, {}).isOk());
  EXPECT_EQ(phone.OperatorSnapshot().role, MeshRole::Phone);
  // A host builds the servers it serves (MB006): a phone builds no circuit relay and answers no dial-back probes; it
  // keeps its media relay (its own in-call hop) and the punch (it is a target, and introduces its contacts).
  EXPECT_EQ(MeshHostInternal::AmpCircuitServer(phone), nullptr);
  EXPECT_NE(MeshHostInternal::AmpMediaRelayServer(phone), nullptr);
  EXPECT_FALSE(advertises(phone, kDialBackProtocolId));
  EXPECT_TRUE(advertises(phone, kAmpPunchProtocolId));
  EXPECT_FALSE(phone.Serving().dht) << "its DHT and directory are clients only";
  EXPECT_FALSE(phone.Serving().directory);
  ASSERT_NE(MeshHostInternal::AmpPunch(phone), nullptr);
  EXPECT_TRUE(MeshHostInternal::AmpPunch(phone)->Introduces()) << "a host introduces unless its configuration says not";
  phone.Stop();

  MeshHost relay{MeshExecutors{}, MetricsRegistry::Global()};
  ASSERT_TRUE(start(relay, MeshRole::ServingNode, MeshServing{.circuit_relay = true}).isOk());
  EXPECT_EQ(relay.OperatorSnapshot().role, MeshRole::ServingNode);
  EXPECT_TRUE(relay.Serving().circuit_relay);
  EXPECT_NE(MeshHostInternal::AmpCircuitServer(relay), nullptr);
  EXPECT_TRUE(advertises(relay, kDialBackProtocolId)) << "a node answers its clients' dial-back probes";
  EXPECT_TRUE(advertises(relay, kCircuitRelayProtocolId));
  EXPECT_FALSE(relay.Serving().dht) << "a relay serving no DHT builds no DHT server";
  EXPECT_EQ(relay.Limits().max_links, pp::mesh::kServerMaxLinks) << "a serving node's table";
  relay.Stop();

  MeshHost desktop{MeshExecutors{}, MetricsRegistry::Global()};
  const auto refused = start(desktop, MeshRole::Desktop, MeshServing{.dht = true, .directory = true});
  ASSERT_FALSE(refused.isOk()) << "a desktop serving others is a contradiction";
  EXPECT_NE(refused.error().message.find("role desktop serves dht, directory"), std::string::npos)
      << refused.error().message;
  EXPECT_FALSE(desktop.IsRunning());

  MeshHost serving_phone{MeshExecutors{}, MetricsRegistry::Global()};
  EXPECT_FALSE(start(serving_phone, MeshRole::Phone, MeshServing{.media_relay = true}).isOk());
}

// A host that carries no one else's traffic switches its introducer off: a punch target only, still advertising the
// punch protocol (it is reached by a punch), introducing no one.
TEST(MeshHostMethodsTest, AHostWithItsIntroducerOffIsAPunchTargetOnly) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(keys);
  MeshHostConfig config;
  config.mesh_enabled = true;
  config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
  config.host.device_ml_dsa_public_key = std::move(keys->public_key);
  config.punch_introducer = false;
  MeshHost host{MeshExecutors{}, MetricsRegistry::Global()};
  ASSERT_TRUE(host.Start(config).isOk());
  ASSERT_NE(MeshHostInternal::AmpPunch(host), nullptr);
  EXPECT_FALSE(MeshHostInternal::AmpPunch(host)->Introduces());
  const auto protocols = MeshHostInternal::Amp(host)->Runtime().LocalCapability().protocols;
  EXPECT_NE(std::find(protocols.begin(), protocols.end(), kAmpPunchProtocolId), protocols.end())
      << "a target is still reached by a punch";
  host.Stop();
}

// Device keys of the wrong size are refused when the host starts, not at its first handshake: amp's identity is made
// once, with the key held by its signer.
TEST(MeshHostMethodsTest, DeviceKeysOfTheWrongSizeAreRefusedAtStart) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(keys);
  for (const bool short_secret : {true, false}) {
    MeshHostConfig config;
    config.mesh_enabled = true;
    config.host.device_ml_dsa_private_key = keys->secret_key;
    config.host.device_ml_dsa_public_key = keys->public_key;
    (short_secret ? *config.host.device_ml_dsa_private_key : *config.host.device_ml_dsa_public_key).pop_back();
    MeshHost host{MeshExecutors{}, MetricsRegistry::Global()};
    auto started = host.Start(config);
    EXPECT_FALSE(started.isOk()) << (short_secret ? "a short secret key" : "a short public key");
    EXPECT_FALSE(host.IsRunning());
  }
}

// The v12 host methods: RegisterEndpoints, PublishLinkState and the DHT's record (FindPeerRecord) answer safely while
// Amp is down — the lookup NotStarted at once.
TEST(MeshHostMethodsTest, TheV12MethodsAnswerSafelyWhileAmpIsDown) {
  MeshHost host{MeshExecutors{}, MetricsRegistry::Global()};
  EXPECT_FALSE(host.RegisterEndpoints("b", {"/ip4/10.0.0.2/udp/1000/adp/2/p2p/QmB"}).isOk());
  host.PublishLinkState(); // kept for when Amp starts
  std::optional<MeshHost::PeerRecordRoe> found;
  host.FindPeerRecord("QmB", [&found](MeshHost::PeerRecordRoe r) { found = std::move(r); });
  ASSERT_TRUE(found.has_value()) << "answered at once";
  ASSERT_FALSE(*found);
  EXPECT_EQ(found->error().GetCode(), AmpDhtProtocol::Err::NotStarted);
}

// RegisterEndpoints: several addresses best first, the first the Preferred.
TEST(MeshHostMethodsTest, RegisterEndpointsKeepsTheOrderGiven) {
  TwoHosts h;
  ASSERT_TRUE(h.Attach());
  const std::string other = "/ip4/10.9.9.9/udp/9/adp/2/p2p/" + h.peer_b;
  ASSERT_TRUE(h.a.RegisterEndpoints("b-by-list", {h.ma_b, other}).isOk());
  const auto guest = h.a.AmpGuest();
  ASSERT_TRUE(guest.has_value());
  EXPECT_TRUE(guest->GetLinkSnapshot("b-by-list").has_endpoint);
  EXPECT_EQ(guest->GetLinkSnapshot("b-by-list").multiaddr, h.ma_b) << "the first is the Preferred";
  EXPECT_FALSE(h.a.RegisterEndpoints("b-by-list", {}).isOk()) << "an empty list";
  h.a.Stop();
  h.b.Stop();
}

// PublishLinkState asked before Amp starts applies when it does, and again after a stop and a new start.
TEST(MeshHostMethodsTest, PublishLinkStateIsKeptAcrossAStart) {
  TwoHosts h;
  h.a.PublishLinkState();
  ASSERT_TRUE(h.Attach());
  const auto published = [&h]() {
    pp::amp::AmpStack* amp = MeshHostInternal::Amp(h.a);
    const auto view = amp ? amp->Runtime().LinkState() : nullptr;
    return view && view->generation > 0;
  };
  h.RunUntil(published, 20);
  EXPECT_TRUE(published()) << "the lane published on its first turns";
  const auto not_asked = [&h]() {
    const auto view = MeshHostInternal::Amp(h.b)->Runtime().LinkState();
    return view && view->generation > 0;
  };
  EXPECT_FALSE(not_asked()) << "a host that never asked publishes nothing";
  h.a.Stop();
  h.b.Stop();
}

// FindPeerRecord hands back the record a lookup found (B published at A; A looks B up).
TEST(MeshHostMethodsTest, FindPeerRecordAnswersTheRecord) {
  TwoHosts h;
  ASSERT_TRUE(h.Attach());
  const auto configure = [](MeshHost& host, const std::string& peer_id, const std::string& ma,
                            const pp::amp::MshIdentity& identity, std::vector<std::string> query) {
    AmpDhtProtocolConfig config;
    config.local_peer_id = peer_id;
    config.listen_multiaddrs = {ma};
    config.current_listen_multiaddrs = [ma]() { return std::vector<std::string>{ma}; };
    config.device_signing_secret = identity.ml_dsa_secret_key;
    config.device_signing_public = identity.ml_dsa_public_key;
    config.query_peer_keys = std::move(query);
    config.participate = true;
    host.ConfigureAmpDht(std::move(config));
  };
  configure(h.a, h.peer_a, h.ma_a, h.id_a, {});
  ASSERT_TRUE(h.b.RegisterEndpoint("a", h.ma_a).isOk());
  configure(h.b, h.peer_b, h.ma_b, h.id_b, {"a"});
  const auto holds_b = [&]() {
    for (const PeerRoutingRecord& record : h.a.DhtNodes()) {
      if (record.peer_id == h.peer_b && !record.multiaddrs.empty()) {
        return true;
      }
    }
    return false;
  };
  h.RunUntil(holds_b);
  ASSERT_TRUE(holds_b()) << "B published its record at A";
  std::optional<MeshHost::PeerRecordRoe> found;
  h.a.FindPeerRecord(h.peer_b, [&found](MeshHost::PeerRecordRoe r) { found = std::move(r); });
  h.RunUntil([&]() { return found.has_value(); });
  ASSERT_TRUE(found.has_value());
  ASSERT_TRUE(*found) << found->error().message;
  EXPECT_EQ((*found)->peer_id, h.peer_b);
  ASSERT_FALSE((*found)->record.multiaddrs.empty());
  EXPECT_EQ((*found)->record.multiaddrs.front(), h.ma_b);
  h.a.Stop();
  h.b.Stop();
}

// The DHT status's `reach.wired` (v16.15) follows the configuration's `reach_held_down`, both ways, whatever
// `reach_gone` is.
TEST(MeshHostMethodsTest, TheDhtStatusSaysWhetherTheReachRecordIsWired) {
  TwoHosts h;
  ASSERT_TRUE(h.Attach());
  const auto wired = [&h]() -> std::optional<bool> {
    const auto status = common::TryParseObject(h.a.DhtOpsStatusJson());
    const common::Object* reach = status ? status->getObject("reach") : nullptr;
    return reach ? common::ObjectBool(*reach, "wired") : std::nullopt;
  };
  const auto configure = [&h](std::function<bool(const std::string&)> held_down) {
    AmpDhtProtocolConfig config;
    config.local_peer_id = h.peer_a;
    config.query_peer_keys = std::vector<std::string>{};
    config.reach_held_down = std::move(held_down);
    config.reach_gone = [](const std::string&) { return false; }; // set either way: it is not what `wired` reads
    h.a.ConfigureAmpDht(std::move(config));
  };
  configure([](const std::string&) { return false; });
  EXPECT_EQ(wired(), std::optional<bool>(true));
  configure({});
  EXPECT_EQ(wired(), std::optional<bool>(false));
  h.a.Stop();
  h.b.Stop();
}

// The probe's verbs (mesh/testing/host_testing.h): a stack attached through the testing header, an association by
// hand, the hot tier, an aborted dial and the punch's candidate addresses.
TEST(MeshHostTestingTest, AProbeWorksItsLinksByHand) {
  MeshHost down{MeshExecutors{}, MetricsRegistry::Global()};
  std::optional<pp::amp::LinkRoe> refused;
  test::EnsureAssociation(down, "b", [&refused](pp::amp::LinkRoe r) { refused = std::move(r); });
  ASSERT_TRUE(refused.has_value()) << "Amp down: answered at once";
  EXPECT_FALSE(*refused);
  EXPECT_FALSE(test::SetPunchLocalCandidateAddrs(down, {"/ip4/203.0.113.1/udp/1/adp/2"}));
  test::MarkHot(down, "b");           // nothing to do
  test::AbortInflightDial(down, "b"); // nothing to do

  TwoHosts h;
  const auto addr_a = pp::adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
  const auto addr_b = pp::adp::IpEndpoint::V4(10, 0, 0, 2, 1000);
  auto stack_a = MakeStack(h.clock, std::make_shared<pp::adp::MemoryDatagramIo>(h.hub, addr_a), &h.peer_a);
  auto stack_b = MakeStack(h.clock, std::make_shared<pp::adp::MemoryDatagramIo>(h.hub, addr_b), &h.peer_b);
  ASSERT_TRUE(stack_a && stack_b);
  stack_b->Runtime().SetAcceptInbound(true);
  h.ma_a = *pp::amp::FormatAdpMultiaddr(addr_a, h.peer_a);
  h.ma_b = *pp::amp::FormatAdpMultiaddr(addr_b, h.peer_b);
  ASSERT_TRUE(test::AttachAmpStack(h.a, std::move(stack_a), h.ma_a));
  ASSERT_TRUE(test::AttachAmpStack(h.b, std::move(stack_b), h.ma_b));
  EXPECT_TRUE(test::SetPunchLocalCandidateAddrs(h.a, {h.ma_a}));

  ASSERT_TRUE(h.a.RegisterEndpoint("b", h.ma_b).isOk());
  std::optional<pp::amp::LinkRoe> associated;
  test::EnsureAssociation(h.a, "b", [&associated](pp::amp::LinkRoe r) { associated = std::move(r); });
  h.RunUntil([&]() { return associated.has_value(); });
  ASSERT_TRUE(associated.has_value());
  ASSERT_TRUE(*associated) << associated->error().message;
  test::MarkHot(h.a, "b");
  EXPECT_EQ(h.a.AmpGuest()->SnapshotByDialKey("b").keepalive_tier, pp::amp::KeepaliveTier::Hot);

  // A dial to an address nothing answers (a peer that is not there), aborted: told at once, not at its timeout.
  std::string silent_peer;
  ASSERT_NE(MakeStack(h.clock,
                      std::make_shared<pp::adp::MemoryDatagramIo>(h.hub, pp::adp::IpEndpoint::V4(10, 0, 0, 77, 1000)),
                      &silent_peer),
            nullptr);
  ASSERT_TRUE(h.a.RegisterEndpoint("silent", "/ip4/10.0.0.78/udp/1000/adp/2/p2p/" + silent_peer).isOk());
  std::optional<pp::amp::LinkRoe> aborted;
  test::EnsureAssociation(h.a, "silent", [&aborted](pp::amp::LinkRoe r) { aborted = std::move(r); });
  h.a.Tick();
  EXPECT_FALSE(aborted.has_value()) << "still dialing";
  test::AbortInflightDial(h.a, "silent");
  h.RunUntil([&]() { return aborted.has_value(); }, 20);
  ASSERT_TRUE(aborted.has_value()) << "told when aborted";
  EXPECT_FALSE(*aborted);
  h.a.Stop();
  h.b.Stop();
}

// The operator snapshot (a status bar's, a node's metrics) never waits for the lane: while another thread holds the
// lane's turn it still answers, with the link count Amp keeps and the lane's own counts asked for, not waited for.
TEST(MeshHostMethodsTest, TheOperatorSnapshotNeverWaitsForTheLane) {
  for (const MeshRole role : {MeshRole::Desktop, MeshRole::ServingNode}) {
    SCOPED_TRACE(role == MeshRole::Desktop ? "desktop" : "serving node");
    auto keys = crypto::MlDsa::GenerateKeyPair();
    ASSERT_TRUE(keys);
    MeshHost host{MeshExecutors{}, MetricsRegistry::Global()};
    MeshHostConfig config;
    config.mesh_enabled = true;
    config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
    config.host.device_ml_dsa_public_key = std::move(keys->public_key);
    config.role = role;
    ASSERT_TRUE(host.Start(config).isOk());
    MeshOperatorSnapshot snap;
    EXPECT_TRUE(test::AnswersWhileTheLaneIsHeld(
        MeshHostInternal::Amp(host)->Runtime(), [&host] { return host.OperatorSnapshot(); }, snap))
        << "the snapshot waited for the lane's turn";
    EXPECT_TRUE(snap.running);
    EXPECT_EQ(snap.role, role);
    host.Stop();
  }
}

} // namespace
} // namespace pp::mesh
