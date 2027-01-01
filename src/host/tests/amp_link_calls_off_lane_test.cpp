#include "amp/L3/ChannelPolicy.h"
#include "mesh/host/ChatPeerLinks.h"
#include "mesh/host/DisclosureGatedPeerLinks.h"
#include "mesh/testing/chat_harness.h"

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <optional>
#include <string>
#include <thread>

// The Amp link port's calls that answer by callback (or not at all) never wait for a drive
// turn off the lane: they are posted. Registration is answered at once and posted. On the lane they run at once.

namespace pp::mesh {
namespace {

using Links = IChatPeerLinks;

/** While it lives, another thread holds the io lane (a drive turn that does not end). */
class LaneHeld {
public:
  explicit LaneHeld(pp::amp::AmpRuntime& runtime) {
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
  auto created = test::ChatHarness::Create();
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
  harness.runtime_b->SetAcceptInbound(true);
  harness.PumpUntil([&] { return associated.has_value(); }, 2000);
  ASSERT_TRUE(associated.has_value()) << "the posted calls ran once the lane was free";
  EXPECT_TRUE(*associated) << "in order: the registration before the association";
}

// ClearWarm undoes MarkWarm through the port (a consumer reached past it to Amp's link manager for this).
TEST(AmpLinkCallsOffLaneTest, ClearWarmUndoesMarkWarm) {
  auto created = test::ChatHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  Links& links = harness.chat_a();
  harness.runtime_b->SetAcceptInbound(true);
  ASSERT_TRUE(links.RegisterEndpoint(harness.peer_id_b, harness.ma_b).isOk());
  std::optional<bool> associated;
  links.EnsureAssociation(harness.peer_id_b, [&](Links::LinkRoe result) { associated = result.isOk(); });
  harness.PumpUntil([&] { return associated.has_value(); }, 2000);
  ASSERT_EQ(associated, std::optional<bool>(true));
  const auto tier = [&] { return harness.runtime_a->SnapshotByDialKey(harness.peer_id_b).keepalive_tier; };
  links.MarkWarm(harness.peer_id_b);
  harness.PumpBoth();
  EXPECT_EQ(tier(), pp::amp::KeepaliveTier::Warm);
  links.ClearWarm(harness.peer_id_b);
  harness.PumpBoth();
  EXPECT_EQ(tier(), pp::amp::KeepaliveTier::None);
}

TEST(AmpLinkCallsOffLaneTest, ARegistrationIsRefusedAtOnceOrInTheBookAfterATurn) {
  auto created = test::ChatHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  Links& links = harness.chat_a();
  EXPECT_FALSE(static_cast<bool>(links.RegisterEndpoint(harness.peer_id_b, "not a multiaddr"))) << "refused at once";
  EXPECT_FALSE(static_cast<bool>(links.RegisterEndpoints(harness.peer_id_b, {"junk", "more junk"})));
  ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint(harness.peer_id_b, harness.ma_b)));
  EXPECT_TRUE(links.GetLinkSnapshot(harness.peer_id_b).has_endpoint) << "a read right after sees it, before the book";
  EXPECT_TRUE(links.PublishedLinkSnapshot(harness.peer_id_b).has_endpoint);
  EXPECT_FALSE(harness.runtime_a->GetLinkSnapshot(harness.peer_id_b).has_endpoint) << "posted: not in the book yet";
  harness.PumpBoth();
  EXPECT_TRUE(harness.runtime_a->GetLinkSnapshot(harness.peer_id_b).has_endpoint) << "in the book after the next turn";
  EXPECT_TRUE(links.GetLinkSnapshot(harness.peer_id_b).has_endpoint);
}

// A key booked alone (an appended address, v16.37) has no address of its own; a registration of it is read as the key's
// own at once, before the book has it, and from the book after the turn. Through the disclosure gate, a peer outside
// the audience has none either way.
TEST(AmpLinkCallsOffLaneTest, ARegistrationOfAKeyBookedAloneIsItsOwnAtOnce) {
  auto created = test::ChatHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  Links& links = harness.chat_a();
  AddressDisclosureGate gate;
  AddressDisclosurePolicy contacts_only;
  contacts_only.audience = DirectAudience::Contacts;
  gate.Publish(contacts_only);
  DisclosureGatedPeerLinks gated(links, gate);
  const std::string& peer = harness.peer_id_b;
  const std::string booked = "/ip4/203.0.113.16/udp/9/adp/2/p2p/" + peer;
  harness.runtime_a->PublishLinkState();
  ASSERT_TRUE(links.AppendEndpoint(peer, booked).valueOr(false));
  harness.runtime_a->PublishLinkState();
  harness.PumpBoth();
  ASSERT_TRUE(links.PublishedLinkSnapshot(peer).has_endpoint);
  EXPECT_FALSE(links.PublishedLinkSnapshot(peer).has_own_endpoint) << "booked alone";
  EXPECT_FALSE(links.GetLinkSnapshot(peer).has_own_endpoint);
  EXPECT_EQ(links.PublishedHeldMultiaddr(peer), std::nullopt);
  EXPECT_EQ(links.PublishedPreferredMultiaddr(peer), booked);

  ASSERT_TRUE(static_cast<bool>(links.RegisterEndpoint(peer, harness.ma_b)));
  EXPECT_FALSE(harness.runtime_a->HeldMultiaddr(peer).has_value()) << "posted: not in the book yet";
  EXPECT_TRUE(links.PublishedLinkSnapshot(peer).has_own_endpoint) << "at once";
  EXPECT_TRUE(links.GetLinkSnapshot(peer).has_own_endpoint);
  EXPECT_EQ(links.PublishedHeldMultiaddr(peer), harness.ma_b);
  EXPECT_FALSE(gated.PublishedLinkSnapshot(peer).has_own_endpoint) << "outside the audience";
  EXPECT_FALSE(gated.GetLinkSnapshot(peer).has_own_endpoint);

  harness.PumpBoth();
  harness.runtime_a->PublishLinkState();
  harness.PumpBoth();
  EXPECT_EQ(harness.runtime_a->HeldMultiaddr(peer), harness.ma_b) << "in the book";
  EXPECT_EQ(links.HeldMultiaddr(peer), harness.ma_b);
  EXPECT_EQ(gated.HeldMultiaddr(peer), harness.ma_b);
  EXPECT_EQ(gated.PublishedHeldMultiaddr(peer), harness.ma_b);
  EXPECT_TRUE(links.PublishedLinkSnapshot(peer).has_own_endpoint);
  EXPECT_TRUE(links.GetLinkSnapshot(peer).has_own_endpoint);
}

TEST(AmpLinkCallsOffLaneTest, OnTheLaneTheyRunAtOnce) {
  auto created = test::ChatHarness::Create();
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
  auto created = test::ChatHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  harness.runtime_a->SetAcceptInbound(true);
  harness.runtime_b->SetAcceptInbound(true);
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
  auto created = test::ChatHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  harness.runtime_b->SetAcceptInbound(true);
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
  auto created = test::ChatHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  harness.runtime_b->SetAcceptInbound(true);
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

// The address-disclosure gate dials a peer outside the audience never, and only uses a link that is up: checked on
// the lane where it is used, so a gated send never waits for the lane's turn.
TEST(AmpLinkCallsOffLaneTest, AGatedSendOutsideTheAudienceNeverWaitsAndNeverDials) {
  auto created = test::ChatHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  harness.runtime_a->SetAcceptInbound(true);
  harness.runtime_b->SetAcceptInbound(true);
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

// A call plans its paths with the dial registry's reads, from its owner after every task:
// published, they answer as the live reads and never wait for the lane's turn.
TEST(AmpLinkCallsOffLaneTest, TheDialRegistrysReadsArePublishedAndNeverWait) {
  auto created = test::ChatHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  harness.runtime_b->SetAcceptInbound(true);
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
