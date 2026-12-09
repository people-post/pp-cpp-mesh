#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "crypto/MlDsa.h"
#include "crypto/PeerId.h"
#include "mesh/host/MeshHost.h"
#include "mesh/testing/mesh_harness_support.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// The host methods (pp-dude CR031 step 4b): what a host reads and sets on MeshHost instead of through the pointers
// that leave at v12. Each answers safely while Amp is down.

namespace pp::mesh {
namespace {

std::unique_ptr<pp::amp::AmpStack> MakeStack(const std::shared_ptr<pp::adp::Clock>& clock,
                                             const std::shared_ptr<pp::adp::DatagramIo>& io, std::string* peer_id_out) {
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
  std::string ma_b;

  bool Attach() {
    const auto addr_a = pp::adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
    const auto addr_b = pp::adp::IpEndpoint::V4(10, 0, 0, 2, 1000);
    auto stack_a = MakeStack(clock, std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_a), &peer_a);
    auto stack_b = MakeStack(clock, std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_b), &peer_b);
    if (!stack_a || !stack_b) {
      return false;
    }
    auto ma_a = pp::amp::FormatAdpMultiaddr(addr_a, peer_a);
    auto mb = pp::amp::FormatAdpMultiaddr(addr_b, peer_b);
    if (!ma_a || !mb) {
      return false;
    }
    ma_b = *mb;
    stack_b->Runtime().SetAcceptInbound(true); // b takes a's dial (Start does this; a bare attach does not)
    return a.AttachAmpStack(std::move(stack_a), *ma_a) && b.AttachAmpStack(std::move(stack_b), ma_b);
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
  h.a.Amp()->Runtime().EnsureAssociation("b",
                                         [connected](pp::amp::PeerLinkManager::LinkRoe r) { *connected = r.isOk(); });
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

} // namespace
} // namespace pp::mesh
