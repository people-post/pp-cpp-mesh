#include "amp/link/AdpMultiaddr.h"
#include "amp/link/Types.h"
#include "crypto/MlDsa.h"
#include "mesh/types/AddressDisclosure.h"
#include "mesh/l4/circuit/CircuitRelayTypes.h"
#include "mesh/l4/circuit/client/CircuitClientCoordinator.h"
#include "mesh/l4/circuit/serve/CircuitRelayServer.h"
#include "mesh/reachability/punch/AmpPunchCoordinator.h"
#include "mesh/testing/mesh_harness_support.h"
#include "mesh/testing/mesh_triple_harness.h"
#include "mesh/testing/raw_json_exchange.h"
#include "mesh/reachability/punch/PunchLinkOps.h"
#include "mesh/reachability/punch/PunchLogic.h"

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <optional>
#include <string>

namespace pp::mesh {
namespace {

/**
 * B introduces (the default). A reaches B only over a relayed link through R and holds no address of B. T's address is
 * in B's book under T's PeerId, no link between B and T is up, and B's audience leaves T out. A asks B, by hand, to
 * introduce it: an introducer serves a connect only over a link to the target that is up, and starts no dial.
 */
class IntroducerReachTest : public ::testing::Test {
protected:
  void SetUp() override {
    auto created = test::AmpMeshTripleHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
    h_ = std::move(*created);
    h_->runtime_a->SetAcceptInbound(true);
    h_->runtime_b->SetAcceptInbound(true);

    // T: a fourth node on the same hub.
    addr_t_ = pp::adp::IpEndpoint::V4(10, 0, 0, 4, 4000);
    io_t_ = std::make_shared<pp::adp::MemoryDatagramIo>(h_->hub, addr_t_);
    auto keys = crypto::MlDsa::GenerateKeyPair();
    ASSERT_TRUE(static_cast<bool>(keys));
    tee_.ml_dsa_secret_key = std::move(keys->secret_key);
    tee_.ml_dsa_public_key = std::move(keys->public_key);
    auto id = test::DeriveTestPeerId(tee_.ml_dsa_public_key);
    ASSERT_TRUE(static_cast<bool>(id));
    peer_id_t_ = *id;
    auto stack = test::MakeHarnessStack(io_t_, h_->clock, tee_, peer_id_t_);
    ASSERT_TRUE(static_cast<bool>(stack));
    stack_t_ = std::move(*stack);
    runtime_t_ = &stack_t_->Runtime();
    runtime_t_->SetAcceptInbound(true);
    runtime_t_->Start();
    auto ma_t = pp::amp::FormatAdpMultiaddr(addr_t_, peer_id_t_);
    ASSERT_TRUE(static_cast<bool>(ma_t));
    ma_t_ = *ma_t;

    ASSERT_TRUE(static_cast<bool>(h_->runtime_a->RegisterEndpoint("relay", h_->ma_r)));
    ASSERT_TRUE(static_cast<bool>(h_->runtime_b->RegisterEndpoint("relay", h_->ma_r)));
    ASSERT_TRUE(static_cast<bool>(h_->runtime_r->RegisterEndpoint(h_->peer_id_b, h_->ma_b)));
    // T in B's book under its PeerId (as a DHT contact is), no link up.
    ASSERT_TRUE(static_cast<bool>(h_->runtime_b->RegisterEndpoint(peer_id_t_, ma_t_)));
    h_->runtime_a->EnableNestedCarrierAccept(true);
    h_->runtime_b->EnableNestedCarrierAccept(true);

    h_->runtime_b->AddLinkEventListener([this](const pp::amp::LinkEvent& e) {
      if (e.peer_id == peer_id_t_ || e.dial_key == peer_id_t_) {
        ++b_events_toward_t_;
      }
    });

    circuit_r_ = std::make_unique<CircuitRelayServer>(*h_->runtime_r);
    circuit_a_ = std::make_unique<CircuitClientCoordinator>(*h_->runtime_a);
    circuit_r_->Start();
    circuit_r_->SetServeInbound(true);
    circuit_a_->Start();

    punch_a_ = std::make_unique<AmpPunchCoordinator>(*h_->runtime_a);
    punch_b_ = std::make_unique<AmpPunchCoordinator>(*h_->runtime_b);
    punch_a_->SetLocalCandidateAddrs({h_->ma_a});
    punch_b_->SetLocalCandidateAddrs({h_->ma_b});
    AddressDisclosurePolicy contacts_only;
    contacts_only.audience = DirectAudience::Contacts; // T is not one, nor is A
    b_audience_.Publish(contacts_only);
    punch_b_->SetAddressDisclosure(&b_audience_);
    ASSERT_TRUE(punch_b_->Introduces()) << "on by default";
    punch_a_->Start();
    punch_b_->Start();
  }

  void TearDown() override {
    if (punch_a_) {
      punch_a_->Stop();
    }
    if (punch_b_) {
      punch_b_->Stop();
    }
    if (circuit_a_) {
      circuit_a_->Stop();
    }
    if (circuit_r_) {
      circuit_r_->Stop();
    }
    punch_a_.reset();
    punch_b_.reset();
    circuit_a_.reset();
    circuit_r_.reset();
    stack_t_.reset();
    h_.reset();
  }

  void PumpAll() {
    h_->PumpAll();
    runtime_t_->Pump();
    runtime_t_->Tick();
  }

  void PumpUntil(const std::function<bool()>& done, size_t rounds) {
    for (size_t i = 0; i < rounds && !done(); ++i) {
      PumpAll();
    }
  }

  /** A's nested link to B over a circuit through R, under B's PeerId; A holds no address of B. */
  void RelayAToB() {
    std::optional<bool> a_ready;
    std::optional<bool> b_ready;
    h_->runtime_a->EnsureAssociation("relay", [&](pp::amp::LinkRoe r) { a_ready = static_cast<bool>(r); });
    h_->runtime_b->EnsureAssociation("relay", [&](pp::amp::LinkRoe r) { b_ready = static_cast<bool>(r); });
    PumpUntil([&] { return a_ready.has_value() && b_ready.has_value(); }, 2000);
    ASSERT_EQ(a_ready, std::optional<bool>(true));
    ASSERT_EQ(b_ready, std::optional<bool>(true));

    CircuitBridgeTarget target;
    target.target_peer_id = h_->peer_id_b;
    target.target_multiaddr = h_->ma_b;
    target.target_protocol = pp::amp::kAmpCircuitCarrierProtocolId;
    std::optional<CircuitClientCoordinator::BridgeRoe> bridged;
    const auto tunnel = circuit_a_->StartBridge(
        "relay", target, {}, {}, [&](CircuitClientCoordinator::BridgeRoe r) { bridged = std::move(r); }, 8000);
    ASSERT_TRUE(static_cast<bool>(tunnel));
    PumpUntil([&] { return bridged.has_value(); }, 2500);
    ASSERT_TRUE(bridged.has_value());
    ASSERT_TRUE(static_cast<bool>(*bridged)) << bridged->error().message;

    std::optional<bool> nested;
    h_->runtime_a->EstablishNestedOverCarrier(h_->peer_id_b, (*bridged)->session, true,
                                              [&](pp::amp::LinkRoe r) { nested = static_cast<bool>(r); });
    PumpUntil([&] { return nested.has_value(); }, 2500);
    ASSERT_EQ(nested, std::optional<bool>(true));
    ASSERT_TRUE(h_->runtime_a->SnapshotByPeerId(h_->peer_id_b).base.carrier_backed);
    ASSERT_EQ(DirectLinks(*h_->runtime_a, h_->peer_id_b), 0u) << "A holds a direct link to B";
  }

  /** A connect for `target`, written by hand: any client's, not only ours (which asks an introducer it can address). */
  test::RawJsonReplies AsksBToConnect(const std::string& target) {
    PunchConnectRequest req;
    req.target_peer_id = target;
    req.addrs = {h_->ma_a};
    return test::RawJsonExchange(
        *h_->runtime_a, [this] { PumpAll(); }, h_->peer_id_b, kAmpPunchProtocolId, {EncodePunchConnect(req)}, 1, 3000,
        PunchJsonChannelPolicy(std::chrono::milliseconds(5000)));
  }

  static std::string Said(const test::RawJsonReplies& r) {
    std::string s = std::string("opened=") + (r.opened ? "true" : "false") + " closed=" + (r.closed ? "true" : "false");
    for (const auto& f : r.frames) {
      s += " frame=" + f;
    }
    return s;
  }

  static size_t DirectLinks(pp::amp::AmpRuntime& runtime, const std::string& peer_id) {
    size_t direct = 0;
    for (const auto& link : runtime.LinksOfPeer(peer_id)) {
      if (!link.base.carrier_backed) {
        ++direct;
      }
    }
    return direct;
  }

  /** T's links from B whose far end is B's own address: what T learned of B. */
  size_t TSeesBAt() const {
    size_t seen = 0;
    for (const auto& link : runtime_t_->LinksOfPeer(h_->peer_id_b)) {
      if (link.remote && *link.remote == h_->addr_b) {
        ++seen;
      }
    }
    return seen;
  }

  std::unique_ptr<test::AmpMeshTripleHarness> h_;
  pp::adp::IpEndpoint addr_t_;
  std::shared_ptr<pp::adp::MemoryDatagramIo> io_t_;
  pp::amp::MshIdentity tee_;
  std::string peer_id_t_;
  std::string ma_t_;
  std::unique_ptr<pp::amp::AmpStack> stack_t_;
  pp::amp::AmpRuntime* runtime_t_ = nullptr;
  std::atomic<int> b_events_toward_t_{0};
  AddressDisclosureGate b_audience_;
  std::unique_ptr<CircuitClientCoordinator> circuit_a_;
  std::unique_ptr<CircuitRelayServer> circuit_r_;
  std::unique_ptr<AmpPunchCoordinator> punch_a_;
  std::unique_ptr<AmpPunchCoordinator> punch_b_;
};

TEST_F(IntroducerReachTest, AConnectForAPeerWithNoLinkUpIsRefusedAndStartsNoDial) {
  ASSERT_NO_FATAL_FAILURE(RelayAToB());
  ASSERT_EQ(h_->runtime_b->LinksOfPeer(peer_id_t_).size(), 0u);

  const auto said = AsksBToConnect(peer_id_t_);
  for (int i = 0; i < 400; ++i) {
    PumpAll();
  }
  ASSERT_TRUE(said.opened) << Said(said);
  ASSERT_EQ(said.frames.size(), 1u) << Said(said);
  EXPECT_NE(said.frames[0].find("target_unknown"), std::string::npos) << Said(said);
  EXPECT_NE(said.frames[0].find("no link to the target is up"), std::string::npos) << Said(said);
  EXPECT_EQ(b_events_toward_t_.load(), 0) << "B started a link toward T";
  EXPECT_EQ(h_->runtime_b->LinksOfPeer(peer_id_t_).size(), 0u) << "B holds a link to T";
  EXPECT_EQ(TSeesBAt(), 0u) << "T holds a link from B at B's own address";
}

// The asker named as the target: introduced over the relayed link that is up, and no direct link comes of it.
TEST_F(IntroducerReachTest, AConnectNamingTheAskerGoesOverItsRelayedLinkAndOpensNoDirectOne) {
  ASSERT_NO_FATAL_FAILURE(RelayAToB());
  const auto said = AsksBToConnect(h_->peer_id_a);
  for (int i = 0; i < 400; ++i) {
    PumpAll();
  }
  ASSERT_TRUE(said.opened) << Said(said);
  ASSERT_EQ(said.frames.size(), 1u) << Said(said);
  EXPECT_NE(said.frames[0].find("\"op\":\"sync\""), std::string::npos) << "introduced: " << Said(said);
  EXPECT_EQ(said.frames[0].find(h_->ma_b), std::string::npos) << "B's own address went to A: " << Said(said);
  EXPECT_EQ(DirectLinks(*h_->runtime_a, h_->peer_id_b), 0u) << "A holds a direct link to B";
  EXPECT_EQ(DirectLinks(*h_->runtime_b, h_->peer_id_a), 0u) << "B holds a direct link to A";
}

} // namespace
} // namespace pp::mesh
