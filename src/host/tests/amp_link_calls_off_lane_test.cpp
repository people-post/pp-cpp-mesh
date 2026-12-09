#include "amp/L3/ChannelPolicy.h"
#include "mesh/host/DisclosureGatedPeerLinks.h"
#include "mesh/host/MeshPorts.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <optional>
#include <string>
#include <thread>

// pp-browser #816, step 4: the Amp link port's calls that answer by callback (or not at all) never wait for a drive
// turn off the lane: they are posted. Registration is answered at once and posted. On the lane they run at once.

namespace pp::mesh {
namespace {

using Links = IChatPeerLinks;

/** While it lives, another thread holds the io lane (a drive turn that does not end). */
class LaneHeld {
public:
  explicit LaneHeld(pp::amp::MeshRuntime& runtime) {
    thread_ = std::thread([&runtime, this] {
      runtime.WithIoLock([this] {
        holding_.set_value();
        let_go_.get_future().wait();
      });
    });
    holding_.get_future().wait();
  }
  ~LaneHeld() {
    let_go_.set_value();
    thread_.join();
  }

private:
  std::promise<void> holding_;
  std::promise<void> let_go_;
  std::thread thread_;
};

/** `call` finished within a second (it did not wait for the lane). */
template <typename Fn>
bool ReturnsAtOnce(Fn&& call) {
  auto done = std::async(std::launch::async, std::forward<Fn>(call));
  return done.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
}

TEST(AmpLinkCallsOffLaneTest, CallsThatAnswerByCallbackNeverWaitForTheLane) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  Links& links = harness.chat_a();
  std::optional<bool> associated;
  {
    LaneHeld held(*harness.runtime_a);
    EXPECT_TRUE(ReturnsAtOnce([&] { return links.RegisterEndpoint(harness.peer_id_b, harness.ma_b).isOk(); }));
    EXPECT_TRUE(ReturnsAtOnce([&] {
      links.EnsureAssociation(harness.peer_id_b, [&](Links::LinkRoe result) { associated = result.isOk(); });
      return true;
    }));
    EXPECT_TRUE(ReturnsAtOnce([&] {
      links.MarkWarm(harness.peer_id_b);
      links.ClearWarm(harness.peer_id_b);
      links.ClearDialBackoff(harness.peer_id_b);
      return true;
    }));
    EXPECT_FALSE(associated.has_value()) << "nothing ran while the lane was held";
  }
  harness.ep_b->SetAcceptEnabled(true);
  harness.PumpUntil([&] { return associated.has_value(); }, 2000);
  ASSERT_TRUE(associated.has_value()) << "the posted calls ran once the lane was free";
  EXPECT_TRUE(*associated) << "in order: the registration before the association";
}

// ClearWarm undoes MarkWarm through the port (pp-cpp-comms reached past it to Amp's link manager for this).
TEST(AmpLinkCallsOffLaneTest, ClearWarmUndoesMarkWarm) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  Links& links = harness.chat_a();
  harness.ep_b->SetAcceptEnabled(true);
  ASSERT_TRUE(links.RegisterEndpoint(harness.peer_id_b, harness.ma_b).isOk());
  std::optional<bool> associated;
  links.EnsureAssociation(harness.peer_id_b, [&](Links::LinkRoe result) { associated = result.isOk(); });
  harness.PumpUntil([&] { return associated.has_value(); }, 2000);
  ASSERT_EQ(associated, std::optional<bool>(true));
  const auto tier = [&] {
    const auto* link = harness.mgr_a().FindLink(harness.peer_id_b);
    return link ? link->GetKeepaliveTier() : pp::amp::KeepaliveTier::None;
  };
  links.MarkWarm(harness.peer_id_b);
  harness.PumpBoth();
  EXPECT_EQ(tier(), pp::amp::KeepaliveTier::Warm);
  links.ClearWarm(harness.peer_id_b);
  harness.PumpBoth();
  EXPECT_EQ(tier(), pp::amp::KeepaliveTier::None);
}

TEST(AmpLinkCallsOffLaneTest, ARegistrationIsRefusedAtOnceOrInTheBookAfterATurn) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  Links& links = harness.chat_a();
  EXPECT_FALSE(static_cast<bool>(links.RegisterEndpoint(harness.peer_id_b, "not a multiaddr"))) << "refused at once";
  EXPECT_FALSE(static_cast<bool>(links.RegisterEndpoints(harness.peer_id_b, {"junk", "more junk"})));
  ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint(harness.peer_id_b, harness.ma_b)));
  EXPECT_TRUE(links.GetLinkSnapshot(harness.peer_id_b).has_endpoint) << "a read right after sees it, before the book";
  EXPECT_TRUE(links.PublishedLinkSnapshot(harness.peer_id_b).has_endpoint);
  EXPECT_FALSE(harness.mgr_a().GetLinkSnapshot(harness.peer_id_b).has_endpoint) << "posted: not in the book yet";
  harness.PumpBoth();
  EXPECT_TRUE(harness.mgr_a().GetLinkSnapshot(harness.peer_id_b).has_endpoint) << "in the book after the next turn";
  EXPECT_TRUE(links.GetLinkSnapshot(harness.peer_id_b).has_endpoint);
}

TEST(AmpLinkCallsOffLaneTest, OnTheLaneTheyRunAtOnce) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  Links& links = harness.chat_a();
  std::optional<bool> in_book;
  harness.runtime_a->PostToIo([&] {
    (void)links.RegisterEndpoint(harness.peer_id_b, harness.ma_b);
    in_book = links.GetLinkSnapshot(harness.peer_id_b).has_endpoint; // the same turn, on the driver's thread
  });
  harness.PumpBoth();
  ASSERT_TRUE(in_book.has_value());
  EXPECT_TRUE(*in_book) << "a lane caller sees its registration at once";
}

TEST(AmpLinkCallsOffLaneTest, ThePublishedReachabilityIsGatedAsTheDirectOne) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  harness.ep_a->SetAcceptEnabled(true);
  harness.ep_b->SetAcceptEnabled(true);
  harness.runtime_a->PublishLinkState();
  AddressDisclosureGate gate;
  AddressDisclosurePolicy contacts_only;
  contacts_only.audience = DirectAudience::Contacts;
  gate.Publish(contacts_only);
  DisclosureGatedPeerLinks gated(harness.chat_a(), gate);

  // b dials a: a has a link to b it did not dial, so b is reachable through the gate.
  ASSERT_TRUE(static_cast<bool>(harness.chat_b().RegisterEndpoint(harness.peer_id_a, harness.ma_a)));
  std::optional<bool> associated;
  harness.chat_b().EnsureAssociation(harness.peer_id_a, [&](Links::LinkRoe result) { associated = result.isOk(); });
  harness.PumpUntil([&] { return associated.has_value(); }, 2000);
  ASSERT_EQ(associated, std::optional<bool>(true));
  harness.PumpUntil([&] { return harness.chat_a().IsConnected(harness.peer_id_b); }, 2000);
  harness.PumpBoth();
  EXPECT_EQ(gated.PublishedIsReachable(harness.peer_id_b), gated.IsReachable(harness.peer_id_b));
  EXPECT_TRUE(gated.PublishedIsReachable(harness.peer_id_b));
  EXPECT_FALSE(gated.PublishedIsReachable("someone else")) << "outside the audience, no link: not reachable";
}

// A host that does not publish (or before the lane's first publish): the published reads are the live ones, so the
// send path is never told "unreachable" for want of a view.
TEST(AmpLinkCallsOffLaneTest, WhileNothingIsPublishedThePublishedReadsAreTheLiveOnes) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  harness.ep_b->SetAcceptEnabled(true);
  Links& links = harness.chat_a();
  ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint(harness.peer_id_b, harness.ma_b)));
  std::optional<bool> associated;
  links.EnsureAssociation(harness.peer_id_b, [&](Links::LinkRoe result) { associated = result.isOk(); });
  harness.PumpUntil([&] { return associated.has_value(); }, 2000);
  ASSERT_EQ(associated, std::optional<bool>(true));
  ASSERT_EQ(harness.runtime_a->LinkState()->generation, 0u) << "this host does not publish";
  EXPECT_TRUE(links.PublishedIsConnected(harness.peer_id_b));
  EXPECT_TRUE(links.PublishedIsReachable(harness.peer_id_b));
  EXPECT_TRUE(links.PublishedLinkSnapshot(harness.peer_id_b).has_endpoint);
}

// The send right after a registration (a contact's addresses changed, then a message): it sees the endpoint, and what
// it posts (open a channel) runs after the registration, so it dials.
TEST(AmpLinkCallsOffLaneTest, ASendRightAfterARegistrationReachesThePeer) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  harness.ep_b->SetAcceptEnabled(true);
  harness.runtime_a->PublishLinkState();
  harness.PumpBoth();
  Links& links = harness.chat_a();
  ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint(harness.peer_id_b, harness.ma_b)));
  ASSERT_TRUE(links.PublishedLinkSnapshot(harness.peer_id_b).has_endpoint) << "the send's reachability check";
  std::optional<bool> associated;
  links.EnsureAssociation(harness.peer_id_b, [&](Links::LinkRoe result) { associated = result.isOk(); });
  harness.PumpUntil([&] { return associated.has_value(); }, 2000);
  EXPECT_EQ(associated, std::optional<bool>(true));
}

// The address-disclosure gate (projects/privacy T1) dials a peer outside the audience never, and only uses a link that
// is up: checked on the lane where it is used, so a gated send never waits for the lane's turn (pp-browser #816).
TEST(AmpLinkCallsOffLaneTest, AGatedSendOutsideTheAudienceNeverWaitsAndNeverDials) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  harness.ep_a->SetAcceptEnabled(true);
  harness.ep_b->SetAcceptEnabled(true);
  ASSERT_TRUE(static_cast<bool>(harness.chat_a().RegisterEndpoint(harness.peer_id_b, harness.ma_b)));
  harness.PumpBoth();
  AddressDisclosureGate gate;
  AddressDisclosurePolicy contacts_only;
  contacts_only.audience = DirectAudience::Contacts; // b is not one
  gate.Publish(contacts_only);
  DisclosureGatedPeerLinks gated(harness.chat_a(), gate);

  std::optional<Links::Failure> refused;
  std::optional<Links::Failure> channel_refused;
  {
    LaneHeld held(*harness.runtime_a);
    EXPECT_TRUE(ReturnsAtOnce([&] {
      gated.EnsureAssociation(harness.peer_id_b, [&](Links::LinkRoe result) {
        if (!result) {
          refused = result.error();
        }
      });
      gated.OpenChannel(harness.peer_id_b, "/test/gated/1", pp::amp::ControlJsonChannelPolicy(),
                        [&](Links::ChannelRoe result) {
                          if (!result) {
                            channel_refused = result.error();
                          }
                        });
      return true;
    })) << "a gated send waited for the lane";
  }
  harness.PumpUntil([&] { return refused.has_value() && channel_refused.has_value(); }, 200);
  ASSERT_TRUE(refused.has_value());
  EXPECT_TRUE(Links::IsEndpointNotRegistered(*refused));
  ASSERT_TRUE(channel_refused.has_value());
  EXPECT_TRUE(Links::IsEndpointNotRegistered(*channel_refused));
  for (int i = 0; i < 20; ++i) {
    harness.PumpBoth();
  }
  EXPECT_FALSE(harness.chat_a().IsConnected(harness.peer_id_b)) << "nothing was dialled";

  // The peer dials us: that link may carry our traffic, and the gated association uses it.
  ASSERT_TRUE(static_cast<bool>(harness.chat_b().RegisterEndpoint(harness.peer_id_a, harness.ma_a)));
  std::optional<bool> b_associated;
  harness.chat_b().EnsureAssociation(harness.peer_id_a, [&](Links::LinkRoe result) { b_associated = result.isOk(); });
  harness.PumpUntil([&] { return harness.chat_a().IsConnected(harness.peer_id_b); }, 2000);
  ASSERT_TRUE(harness.chat_a().IsConnected(harness.peer_id_b));
  std::optional<bool> associated;
  gated.EnsureAssociation(harness.peer_id_b, [&](Links::LinkRoe result) { associated = result.isOk(); });
  harness.PumpUntil([&] { return associated.has_value(); }, 2000);
  EXPECT_EQ(associated, std::optional<bool>(true)) << "over the link the peer opened";
}

// A call plans its paths with the dial registry's reads, from its owner after every task (pp-browser #816, step 5c):
// published, they answer as the live reads and never wait for the lane's turn.
TEST(AmpLinkCallsOffLaneTest, TheDialRegistrysReadsArePublishedAndNeverWait) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  harness.ep_b->SetAcceptEnabled(true);
  harness.runtime_a->PublishLinkState();
  Links& links = harness.chat_a();
  ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint(harness.peer_id_b, harness.ma_b)));
  std::optional<bool> associated;
  links.EnsureAssociation(harness.peer_id_b, [&](Links::LinkRoe result) { associated = result.isOk(); });
  harness.PumpUntil([&] { return associated.has_value(); }, 2000);
  ASSERT_EQ(associated, std::optional<bool>(true));
  for (int i = 0; i < 5; ++i) {
    harness.PumpBoth();
  }
  EXPECT_EQ(links.PublishedPreferredMultiaddr(harness.peer_id_b), links.PreferredMultiaddr(harness.peer_id_b));
  EXPECT_EQ(links.PublishedIsConnectedRelayed(harness.peer_id_b), links.IsConnectedRelayed(harness.peer_id_b));
  EXPECT_TRUE(links.PublishedIsConnectedDirect(harness.peer_id_b)) << "an ADP link, not a carrier";
  EXPECT_FALSE(links.PublishedIsConnectedRelayed(harness.peer_id_b));
  EXPECT_FALSE(links.PublishedIsConnectedDirect("nobody"));
  {
    LaneHeld held(*harness.runtime_a);
    EXPECT_TRUE(ReturnsAtOnce([&] {
      return links.PublishedIsConnectedDirect(harness.peer_id_b) &&
             links.PublishedPreferredMultiaddr(harness.peer_id_b).has_value() &&
             !links.PublishedIsConnectedRelayed(harness.peer_id_b);
    })) << "a published read waited for the lane";
  }
}

} // namespace
} // namespace pp::mesh
