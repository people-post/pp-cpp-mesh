#include "amp/link/Types.h"
#include "mesh/host/ChatPeerLinks.h"
#include "mesh/host/DisclosureGatedPeerLinks.h"
#include "mesh/l4/circuit/CircuitRelayTypes.h"
#include "mesh/l4/circuit/client/CircuitClientCoordinator.h"
#include "mesh/l4/circuit/serve/CircuitRelayServer.h"
#include "mesh/testing/mesh_triple_harness.h"

#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <string>

namespace pp::mesh {
namespace {

using Links = IChatPeerLinks;

/**
 * A reaches B only over a relayed (nested) link through R, under B's PeerId. A also holds B's direct address under
 * another key ("b"), and no direct link to B is up. An association over a link that is up, asked by that key, is
 * answered by the relayed link and never dials B's address.
 */
class ExistingLinkAnswerTest : public ::testing::Test {
protected:
  void SetUp() override {
    auto created = test::AmpMeshTripleHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
    harness_ = std::move(*created);
    harness_->runtime_a->SetAcceptInbound(true);
    harness_->runtime_b->SetAcceptInbound(true);
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("relay", harness_->ma_r)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_b->RegisterEndpoint("relay", harness_->ma_r)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint(harness_->peer_id_b, harness_->ma_b)));
    harness_->runtime_a->EnableNestedCarrierAccept(true);
    harness_->runtime_b->EnableNestedCarrierAccept(true);
    circuit_r_ = std::make_unique<CircuitRelayServer>(*harness_->runtime_r);
    circuit_a_ = std::make_unique<CircuitClientCoordinator>(*harness_->runtime_a);
    circuit_r_->Start();
    circuit_r_->SetServeInbound(true);
    circuit_a_->Start();
    links_a_ = NewAmpChatPeerLinks(*harness_->runtime_a);
  }

  void TearDown() override {
    if (circuit_a_) {
      circuit_a_->Stop();
    }
    if (circuit_r_) {
      circuit_r_->Stop();
    }
    links_a_.reset();
    circuit_a_.reset();
    circuit_r_.reset();
    harness_.reset();
  }

  /** A's nested link to B over a circuit through R, under B's PeerId. */
  void RelayAToB() {
    std::optional<bool> a_ready;
    std::optional<bool> b_ready;
    harness_->runtime_a->EnsureAssociation("relay", [&](pp::amp::LinkRoe r) { a_ready = static_cast<bool>(r); });
    harness_->runtime_b->EnsureAssociation("relay", [&](pp::amp::LinkRoe r) { b_ready = static_cast<bool>(r); });
    harness_->PumpUntil([&] { return a_ready.has_value() && b_ready.has_value(); }, 2000);
    ASSERT_EQ(a_ready, std::optional<bool>(true));
    ASSERT_EQ(b_ready, std::optional<bool>(true));

    CircuitBridgeTarget target;
    target.target_peer_id = harness_->peer_id_b;
    target.target_multiaddr = harness_->ma_b;
    target.target_protocol = pp::amp::kAmpCircuitCarrierProtocolId;
    std::optional<CircuitClientCoordinator::BridgeRoe> bridged;
    const auto tunnel = circuit_a_->StartBridge(
        "relay", target, {}, {}, [&](CircuitClientCoordinator::BridgeRoe r) { bridged = std::move(r); }, 8000);
    ASSERT_TRUE(static_cast<bool>(tunnel));
    harness_->PumpUntil([&] { return bridged.has_value(); }, 2500);
    ASSERT_TRUE(bridged.has_value());
    ASSERT_TRUE(static_cast<bool>(*bridged)) << bridged->error().message;
    ASSERT_TRUE((*bridged)->session);

    std::optional<bool> nested;
    harness_->runtime_a->EstablishNestedOverCarrier(harness_->peer_id_b, (*bridged)->session, true,
                                                    [&](pp::amp::LinkRoe r) { nested = static_cast<bool>(r); });
    harness_->PumpUntil([&] { return nested.has_value(); }, 2500);
    ASSERT_EQ(nested, std::optional<bool>(true));
    ASSERT_TRUE(harness_->runtime_a->SnapshotByPeerId(harness_->peer_id_b).base.carrier_backed);
  }

  /** A's Connected links to B that are not relayed. */
  size_t DirectLinksAToB() const {
    size_t direct = 0;
    for (const auto& link : harness_->runtime_a->LinksOfPeer(harness_->peer_id_b)) {
      if (!link.base.carrier_backed) {
        ++direct;
      }
    }
    return direct;
  }

  std::unique_ptr<test::AmpMeshTripleHarness> harness_;
  std::unique_ptr<CircuitClientCoordinator> circuit_a_;
  std::unique_ptr<CircuitRelayServer> circuit_r_;
  std::unique_ptr<Links> links_a_;
};

TEST_F(ExistingLinkAnswerTest, AnAssociationOverTheRelayedLinkThatIsUpNeverDialsTheDirectAddress) {
  ASSERT_NO_FATAL_FAILURE(RelayAToB());
  ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("b", harness_->ma_b)));
  ASSERT_TRUE(links_a_->IsConnected("b")) << "the relayed link to B's PeerId counts for the key";
  ASSERT_EQ(DirectLinksAToB(), 0u);

  std::optional<bool> associated;
  links_a_->EnsureExistingAssociation("b", "refused", [&](Links::LinkRoe r) { associated = static_cast<bool>(r); });
  harness_->PumpUntil([&] { return associated.has_value(); }, 2000);
  EXPECT_EQ(associated, std::optional<bool>(true)) << "answered by the relayed link";
  for (int i = 0; i < 400; ++i) {
    harness_->PumpAll();
  }
  EXPECT_EQ(DirectLinksAToB(), 0u) << "a direct link to B came up";
  EXPECT_NE(harness_->runtime_a->GetLinkSnapshot("b").phase, pp::amp::PeerLinkPhase::Dialing);
}

TEST_F(ExistingLinkAnswerTest, ThroughTheGateAPeerOutsideTheAudienceIsAnsweredByTheRelayedLinkAndNotDialled) {
  ASSERT_NO_FATAL_FAILURE(RelayAToB());
  ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("b", harness_->ma_b)));
  AddressDisclosureGate gate;
  AddressDisclosurePolicy contacts_only;
  contacts_only.audience = DirectAudience::Contacts; // B is not one
  gate.Publish(contacts_only);
  DisclosureGatedPeerLinks gated(*links_a_, gate);

  std::optional<bool> associated;
  gated.EnsureAssociation("b", [&](Links::LinkRoe r) { associated = static_cast<bool>(r); });
  harness_->PumpUntil([&] { return associated.has_value(); }, 2000);
  EXPECT_EQ(associated, std::optional<bool>(true));
  for (int i = 0; i < 400; ++i) {
    harness_->PumpAll();
  }
  EXPECT_EQ(DirectLinksAToB(), 0u) << "a direct link to B came up";
}

TEST_F(ExistingLinkAnswerTest, WithNoLinkUpTheAssociationIsRefusedAndNothingIsDialled) {
  ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("b", harness_->ma_b)));
  std::optional<Links::LinkRoe> result;
  links_a_->EnsureExistingAssociation("b", "refused here", [&](Links::LinkRoe r) { result = std::move(r); });
  harness_->PumpUntil([&] { return result.has_value(); }, 200);
  ASSERT_TRUE(result.has_value());
  ASSERT_FALSE(static_cast<bool>(*result));
  EXPECT_TRUE(Links::IsEndpointNotRegistered(result->error()));
  EXPECT_EQ(result->error().message, "refused here");
  for (int i = 0; i < 100; ++i) {
    harness_->PumpAll();
  }
  EXPECT_EQ(DirectLinksAToB(), 0u);
}

} // namespace
} // namespace pp::mesh
