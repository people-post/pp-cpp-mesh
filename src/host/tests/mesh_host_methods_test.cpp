#include "amp/L1/Clock.h"
#include "mesh/host/MeshHostInternal.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "crypto/MlDsa.h"
#include "crypto/PeerId.h"
#include "common/Logger.h"
#include "mesh/host/MeshHost.h"
#include "mesh/testing/host_testing.h"
#include "mesh/testing/mesh_harness_support.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// The host methods (pp-dude CR031 step 4b): what a host reads and sets on MeshHost — the pointers are the mesh's own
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
  // v11.3 (CR031 step 8).
  EXPECT_TRUE(host.DhtNodes().empty());
  EXPECT_FALSE(host.SetDirectoryNodesProvider([]() { return std::vector<MeshNodeHit>{}; }));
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
  h.RunUntil([] { return false; }, 2);
  const MeshOperatorSnapshot second = h.a.OperatorSnapshot();
  EXPECT_FALSE(second.open_channels_by_protocol.empty()) << "the capability channel, counted on the lane";

  h.a.RemoveLinkEventListener(listener);
  h.a.Stop();
  h.b.Stop();
}

// The guest view (CR031 step 6): a library hosted on the mesh — pp-ledger in pp-node — serves and opens through it,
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

// The directory by pull and by request (v11.3): B's node role serves its list from a provider, asked at each request;
// A lists the nodes through the host, the Amp twin of the relay's phone book.
TEST(MeshHostMethodsTest, TheDirectoryServesFromAProviderAndListsThroughTheHost) {
  TwoHosts h;
  ASSERT_TRUE(h.Attach());
  AmpDirectoryProtocolConfig served;
  served.local_peer_id = h.peer_b;
  h.b.ConfigureAmpDirectory(served);
  auto asked = std::make_shared<std::atomic<int>>(0);
  ASSERT_TRUE(h.b.SetDirectoryNodesProvider([asked]() {
    ++*asked;
    MeshNodeHit node;
    node.account_id = "account:node-b";
    node.entity_kind = "mesh_node";
    return std::vector<MeshNodeHit>{node};
  }));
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
  EXPECT_EQ(asked->load(), 1) << "the provider, asked at the request";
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

// The lane's turn budget by role (v11.3; pp-dude set 10 ms itself before): a phone's and a desktop's lane yields after
// 10 ms of posted tasks, a serving node's runs them through. Seen in Amp's count of turns that stopped at the budget.
TEST(MeshHostMethodsTest, TheLanesTurnBudgetFollowsTheRoleAndItsTuning) {
  EXPECT_EQ(BudgetsFor(MeshRole::Phone).turn_budget, std::chrono::milliseconds(10));
  EXPECT_EQ(BudgetsFor(MeshRole::Desktop).turn_budget, std::chrono::milliseconds(10));
  EXPECT_EQ(BudgetsFor(MeshRole::ServingNode).turn_budget, std::chrono::milliseconds(10));

  const auto over_budget = [](MeshRole role, MeshTuning tuning = {}) -> uint64_t {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    EXPECT_TRUE(keys);
    MeshHost host{MeshExecutors{}, MetricsRegistry::Global()};
    MeshHostConfig config;
    config.mesh_enabled = true;
    config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
    config.host.device_ml_dsa_public_key = std::move(keys->public_key);
    config.role = role;
    config.tuning = tuning;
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
  EXPECT_EQ(over_budget(MeshRole::ServingNode, MeshTuning{.turn_budget = std::chrono::microseconds(0)}), 0u)
      << "the configuration turns it off";
}

// The configuration overrides the role's preset field by field (MeshTuning); the operator snapshot says what the host
// runs with; a configuration Amp refuses fails the start before the socket is bound.
TEST(MeshHostMethodsTest, TheConfigurationOverridesThePresetAndTheSnapshotSaysTheLimits) {
  const auto start = [](MeshHost& host, MeshTuning tuning) {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    EXPECT_TRUE(keys);
    MeshHostConfig config;
    config.mesh_enabled = true;
    config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
    config.host.device_ml_dsa_public_key = std::move(keys->public_key);
    config.role = MeshRole::Desktop;
    config.tuning = tuning;
    return host.Start(config);
  };

  MeshHost tuned{MeshExecutors{}, MetricsRegistry::Global()};
  ASSERT_TRUE(start(tuned, MeshTuning{.opens = 7, .min_rekey_interval = std::chrono::seconds(30)}).isOk());
  const MeshRoleBudgets limits = tuned.OperatorSnapshot().limits;
  EXPECT_EQ(limits.opens, 7u);
  EXPECT_EQ(limits.min_rekey_interval, std::chrono::seconds(30));
  EXPECT_EQ(limits.per_source, BudgetsFor(MeshRole::Desktop).per_source) << "an unset field keeps the role's";
  EXPECT_EQ(limits.turn_budget, BudgetsFor(MeshRole::Desktop).turn_budget);
  tuned.Stop();

  MeshHost refused{MeshExecutors{}, MetricsRegistry::Global()};
  const auto started = start(refused, MeshTuning{.max_sources = 0}); // a per-source budget with no source counted
  EXPECT_FALSE(started.isOk());
  EXPECT_FALSE(refused.OperatorSnapshot().running);
}

// The role (step 4d): a host runs as what its product says, unless it serves others — then it is a serving node (its
// table and budgets: MakeMeshLinkConfig, amp_link_config_test). Started on a real socket, as a product starts one.
TEST(MeshHostMethodsTest, AHostRunsAsItsRoleAndServingMakesItAServingNode) {
  const auto start = [](MeshHost& host, MeshRole role, bool relay) {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    ASSERT_TRUE(keys);
    MeshHostConfig config;
    config.mesh_enabled = true;
    config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
    config.host.device_ml_dsa_public_key = std::move(keys->public_key);
    config.role = role;
    config.host_circuit_relay = relay;
    ASSERT_TRUE(host.Start(config).isOk());
  };

  MeshHost phone{MeshExecutors{}, MetricsRegistry::Global()};
  start(phone, MeshRole::Phone, false);
  EXPECT_EQ(phone.OperatorSnapshot().role, MeshRole::Phone);
  phone.Stop();

  MeshHost relay{MeshExecutors{}, MetricsRegistry::Global()};
  start(relay, MeshRole::Phone, true);
  EXPECT_EQ(relay.OperatorSnapshot().role, MeshRole::ServingNode) << "serving others makes it a serving node";
  relay.Stop();
}

/** The warnings the mesh host's logger told while it was capturing. */
class CapturedWarnings : public logging::Handler {
public:
  void emit(logging::Level level, const std::string& /*logger*/, const std::string& message) override {
    std::lock_guard lock(mu_);
    if (capturing_ && (level == logging::Level::WARNING || level == logging::Level::INFO)) {
      warnings_.push_back((level == logging::Level::WARNING ? "W " : "I ") + message);
    }
  }
  void Capture(bool on) {
    std::lock_guard lock(mu_);
    capturing_ = on;
  }
  std::vector<std::string> Take() {
    std::lock_guard lock(mu_);
    return std::exchange(warnings_, {});
  }

private:
  std::mutex mu_;
  bool capturing_ = false;
  std::vector<std::string> warnings_;
};

// A role asked for and overridden (v11.4.1): a Phone or Desktop host that serves others runs as a serving node, and
// Start says so once, with why — a warning for a phone, info for a desktop (pp-dude's node role, expected). One that
// asks for ServingNode, or serves nobody, hears nothing.
TEST(MeshHostMethodsTest, ARoleOverriddenByServingIsLoggedOnce) {
  static const auto captured = std::make_shared<CapturedWarnings>(); // a logger keeps its handlers: added once
  static const bool added = (logging::getLogger("MeshHost").addHandler(captured), true);
  (void)added;
  const auto start = [](MeshRole role, bool directory) {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    EXPECT_TRUE(keys);
    MeshHostConfig config;
    config.mesh_enabled = true;
    config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
    config.host.device_ml_dsa_public_key = std::move(keys->public_key);
    config.role = role;
    config.host_directory = directory;
    MeshHost host{MeshExecutors{}, MetricsRegistry::Global()};
    captured->Capture(true);
    EXPECT_TRUE(host.Start(config).isOk());
    captured->Capture(false);
    host.Stop();
    std::vector<std::string> overrides;
    for (std::string& warning : captured->Take()) {
      if (warning.find("overridden") != std::string::npos) {
        overrides.push_back(std::move(warning));
      }
    }
    return overrides;
  };
  const auto desktop = start(MeshRole::Desktop, true);
  ASSERT_EQ(desktop.size(), 1u);
  EXPECT_EQ(desktop.front().rfind("I ", 0), 0u) << "info for a desktop: " << desktop.front();
  EXPECT_NE(desktop.front().find("role desktop overridden: runs as serving_node because it hosts directory"),
            std::string::npos)
      << desktop.front();
  const auto phone = start(MeshRole::Phone, true);
  ASSERT_EQ(phone.size(), 1u);
  EXPECT_EQ(phone.front().rfind("W ", 0), 0u) << "a warning for a phone: " << phone.front();
  EXPECT_NE(phone.front().find("role phone overridden"), std::string::npos) << phone.front();
  EXPECT_TRUE(start(MeshRole::ServingNode, true).empty()) << "asked for what it runs as";
  EXPECT_TRUE(start(MeshRole::Phone, false).empty()) << "serves nobody: runs as asked";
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

} // namespace
} // namespace pp::mesh
