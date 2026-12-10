#include "mesh/host/DisclosureGatedPeerLinks.h"
#include "mesh/host/ChatPeerLinks.h"

#include "mesh/testing/chat_harness.h"

#include <gtest/gtest.h>

#include <optional>

namespace pp::mesh {
namespace {

using Links = IChatPeerLinks;

std::optional<bool> Associate(test::ChatHarness& harness, Links& links, const std::string& key,
                              std::optional<Links::Failure>* failure = nullptr) {
  std::optional<bool> done;
  links.EnsureAssociation(key, [&](Links::LinkRoe result) {
    done = static_cast<bool>(result);
    if (!result && failure) {
      *failure = result.error();
    }
  });
  harness.PumpUntil([&] { return done.has_value(); }, 2000);
  return done;
}

// projects/privacy T1: people-facing transports never dial a peer outside the audience — it learns
// our address only from a link that already exists (P003).
TEST(DisclosureGatedPeerLinksTest, DialsOnlyTheAudienceOrOverAnExistingLink) {
  auto created = test::ChatHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  harness.runtime_a->SetAcceptInbound(true);
  harness.runtime_b->SetAcceptInbound(true);
  ASSERT_TRUE(static_cast<bool>(harness.chat_links_a->RegisterEndpoint(harness.peer_id_b, harness.ma_b)));
  harness.PumpBoth(); // a registration off the lane is posted: in the book after the next turn

  AddressDisclosureGate gate;
  AddressDisclosurePolicy contacts_only;
  contacts_only.audience = DirectAudience::Contacts;
  gate.Publish(contacts_only);
  DisclosureGatedPeerLinks gated(*harness.chat_links_a, gate);

  EXPECT_FALSE(gated.IsReachable(harness.peer_id_b)) << "an address is booked, but not one we may dial";
  EXPECT_FALSE(gated.GetLinkSnapshot(harness.peer_id_b).has_endpoint);
  std::optional<Links::Failure> failure;
  EXPECT_EQ(Associate(harness, gated, harness.peer_id_b, &failure), std::optional<bool>(false));
  ASSERT_TRUE(failure.has_value());
  EXPECT_TRUE(Links::IsEndpointNotRegistered(*failure));
  EXPECT_FALSE(harness.chat_links_a->IsConnected(harness.peer_id_b)) << "nothing was dialed";

  // The peer dials us (it had our address): that link may carry our traffic.
  ASSERT_TRUE(static_cast<bool>(harness.chat_links_b->RegisterEndpoint(harness.peer_id_a, harness.ma_a)));
  ASSERT_EQ(Associate(harness, *harness.chat_links_b, harness.peer_id_a), std::optional<bool>(true));
  harness.PumpUntil([&] { return harness.chat_links_a->IsConnected(harness.peer_id_b); }, 2000);
  ASSERT_TRUE(harness.chat_links_a->IsConnected(harness.peer_id_b));
  EXPECT_EQ(gated.IsReachable(harness.peer_id_b), harness.chat_links_a->IsReachable(harness.peer_id_b));
  EXPECT_TRUE(gated.GetLinkSnapshot(harness.peer_id_b).has_endpoint);
  EXPECT_EQ(Associate(harness, gated, harness.peer_id_b), std::optional<bool>(true));
}

TEST(DisclosureGatedPeerLinksTest, AllowedPeerDialsAsBefore) {
  auto created = test::ChatHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  harness.runtime_b->SetAcceptInbound(true);
  ASSERT_TRUE(static_cast<bool>(harness.chat_links_a->RegisterEndpoint(harness.peer_id_b, harness.ma_b)));
  harness.PumpBoth(); // a registration off the lane is posted: in the book after the next turn

  AddressDisclosureGate gate;
  AddressDisclosurePolicy contacts;
  contacts.audience = DirectAudience::Contacts;
  contacts.contacts.insert(harness.peer_id_b);
  gate.Publish(contacts);
  DisclosureGatedPeerLinks gated(*harness.chat_links_a, gate);

  EXPECT_EQ(gated.IsReachable(harness.peer_id_b), harness.chat_links_a->IsReachable(harness.peer_id_b));
  EXPECT_TRUE(gated.GetLinkSnapshot(harness.peer_id_b).has_endpoint);
  EXPECT_EQ(Associate(harness, gated, harness.peer_id_b), std::optional<bool>(true));
}

/** A few link walks on both sides (each a housekeeping interval apart): what changed is published. */
void Walks(test::ChatHarness& harness) {
  for (int i = 0; i < 4; ++i) {
    harness.PumpUntil([] { return false; }, 20);
    harness.clock->Advance(pp::amp::kDefaultHousekeepingInterval.count());
  }
}

// pp-browser #816: the UI reads link state from what the lane published, never under the io lock, and through the
// gate it gets the same answers the direct reads give.
TEST(DisclosureGatedPeerLinksTest, ThePublishedReadsAnswerAsTheDirectOnesThroughTheGate) {
  auto created = test::ChatHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  harness.runtime_a->SetAcceptInbound(true);
  harness.runtime_b->SetAcceptInbound(true);
  harness.runtime_a->PublishLinkState();
  ASSERT_TRUE(static_cast<bool>(harness.chat_links_a->RegisterEndpoint(harness.peer_id_b, harness.ma_b)));

  AddressDisclosureGate gate;
  AddressDisclosurePolicy contacts_only;
  contacts_only.audience = DirectAudience::Contacts;
  gate.Publish(contacts_only);
  DisclosureGatedPeerLinks gated(*harness.chat_links_a, gate);
  auto expect_same = [&](const char* when) {
    const MeshPeerLinkSnapshot direct = gated.GetLinkSnapshot(harness.peer_id_b);
    const MeshPeerLinkSnapshot published = gated.PublishedLinkSnapshot(harness.peer_id_b);
    EXPECT_EQ(published.phase, direct.phase) << when;
    EXPECT_EQ(published.has_endpoint, direct.has_endpoint) << when;
    EXPECT_EQ(published.multiaddr, direct.multiaddr) << when;
    EXPECT_EQ(gated.PublishedIsConnected(harness.peer_id_b), gated.IsConnected(harness.peer_id_b)) << when;
  };

  Walks(harness);
  EXPECT_FALSE(gated.PublishedLinkSnapshot(harness.peer_id_b).has_endpoint) << "booked, but not ours to dial";
  expect_same("outside the audience, no link");

  ASSERT_TRUE(static_cast<bool>(harness.chat_links_b->RegisterEndpoint(harness.peer_id_a, harness.ma_a)));
  ASSERT_EQ(Associate(harness, *harness.chat_links_b, harness.peer_id_a), std::optional<bool>(true));
  harness.PumpUntil([&] { return harness.chat_links_a->IsConnected(harness.peer_id_b); }, 2000);
  Walks(harness);
  EXPECT_TRUE(gated.PublishedIsConnected(harness.peer_id_b));
  EXPECT_TRUE(gated.PublishedLinkSnapshot(harness.peer_id_b).has_endpoint) << "the peer's own link may carry it";
  expect_same("over the link the peer opened");
}

} // namespace
} // namespace pp::mesh
