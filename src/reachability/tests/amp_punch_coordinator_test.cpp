#include "mesh/reachability/punch/AmpPunchCoordinator.h"
#include "mesh/reachability/punch/PunchLogic.h"
#include "mesh/reachability/punch/PunchTypes.h"
#include "mesh/shared/JobBookings.h"

#include "amp/L3/ChannelPolicy.h"
#include "amp/link/LinkIdentity.h"
#include "common/SettledWait.h"
#include "mesh/testing/mesh_test_harness.h"
#include "mesh/testing/mesh_triple_harness.h"

#include <gtest/gtest.h>

#include <algorithm>

#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <vector>
namespace pp::mesh {
namespace {

/** Shared prelude for SyncWindowExpiry stage tests: A↔R↔B associated, no A↔B. */
struct PunchExpiryStageFixture {
  std::unique_ptr<pp::mesh::test::AmpMeshTripleHarness> harness;
  std::string blackhole_a;
  std::string blackhole_b;

  static testing::AssertionResult Create(PunchExpiryStageFixture* out) {
    auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
    if (!created) {
      return testing::AssertionFailure() << created.error().message;
    }
    out->harness = std::move(*created);
    out->harness->runtime_a->SetAcceptInbound(true);
    out->harness->runtime_b->SetAcceptInbound(true);
    if (!out->harness->runtime_a->RegisterEndpoint("introducer", out->harness->ma_r) ||
        !out->harness->runtime_b->RegisterEndpoint("introducer", out->harness->ma_r) ||
        !out->harness->runtime_r->RegisterEndpoint(out->harness->peer_id_a, out->harness->ma_a) ||
        !out->harness->runtime_r->RegisterEndpoint(out->harness->peer_id_b, out->harness->ma_b)) {
      return testing::AssertionFailure() << "RegisterEndpoint failed";
    }
    out->blackhole_a = "/ip4/192.0.2.1/udp/1/adp/2/p2p/" + out->harness->peer_id_a;
    out->blackhole_b = "/ip4/192.0.2.1/udp/1/adp/2/p2p/" + out->harness->peer_id_b;
    return testing::AssertionSuccess();
  }

  void PumpAll() { harness->PumpAll(); }

  bool AssocAAndBToIntroducer() {
    bool a_ready = false;
    bool b_ready = false;
    harness->runtime_a->EnsureAssociation("introducer", [&](pp::amp::LinkRoe r) { a_ready = static_cast<bool>(r); });
    harness->runtime_b->EnsureAssociation("introducer", [&](pp::amp::LinkRoe r) { b_ready = static_cast<bool>(r); });
    harness->PumpUntil([&] { return a_ready && b_ready; }, 2000);
    return a_ready && b_ready;
  }
};

/**
 * Link events of the punching peers, kept in memory and printed only when a check fails: a punched
 * link lost under full-suite load says which end dropped what, and why (I/O during the run hides it).
 */
class LinkEventLog {
public:
  /** The listener shares the lines, so a runtime outliving the log (torn down after it) stays safe. */
  void Watch(pp::amp::AmpRuntime& runtime, const std::string& who, std::shared_ptr<pp::adp::VirtualClock> clock) {
    runtime.AddLinkEventListener([lines = lines_, who, clock](const pp::amp::LinkEvent& e) {
      std::ostringstream line;
      line << "t=" << clock->NowMs() << " " << who << " " << pp::amp::LinkEventKindName(e.kind) << " key=" << e.dial_key
           << " peer=" << e.peer_id.substr(0, 12) << " outbound=" << e.outbound
           << " reason=" << pp::amp::LinkDropReasonName(e.reason) << " was_connected=" << e.was_connected
           << " rx_age_ms=" << e.last_rx_age_ms;
      const std::lock_guard lock(lines->mu);
      lines->text.push_back(line.str());
    });
  }

  std::string Text() const {
    const std::lock_guard lock(lines_->mu);
    std::string text = "link events:";
    for (const auto& line : lines_->text) {
      text += "\n  " + line;
    }
    return text;
  }

private:
  struct Lines {
    std::mutex mu;
    std::vector<std::string> text;
  };
  std::shared_ptr<Lines> lines_ = std::make_shared<Lines>();
};

/** The harness drive a test pumps while a sync punch blocks (test::WhilePumping). */
std::function<void()> MakeTriplePunchPump(pp::mesh::test::AmpMeshTripleHarness& harness) {
  return [&harness]() { harness.PumpAll(); };
}

TEST(AmpPunchCoordinatorTest, NotStartedReturnsCodedFailure) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  AmpPunchCoordinator punch(*harness->runtime_a);
  auto punched =
      test::WhilePumping([&] { return punch.TryColdPunch("introducer", harness->peer_id_b, {harness->ma_a}, 1000); },
                         [&] { harness->PumpBoth(); });
  ASSERT_FALSE(static_cast<bool>(punched));
  EXPECT_EQ(punched.error().GetCode(), AmpPunchCoordinator::Err::NotStarted);
}

TEST(AmpPunchCoordinatorTest, StartedRequiresIntroducerEndpoint) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  AmpPunchCoordinator punch(*harness->runtime_a);
  punch.Start();
  auto punched =
      test::WhilePumping([&] { return punch.TryColdPunch("introducer", harness->peer_id_b, {harness->ma_a}, 1000); },
                         [&] { harness->PumpBoth(); });
  ASSERT_FALSE(static_cast<bool>(punched));
  EXPECT_EQ(punched.error().GetCode(), AmpPunchCoordinator::Err::EndpointNotRegistered);
  punch.Stop();
}

TEST(AmpPunchCoordinatorTest, SeedIntroducerColdPunchConnectsAToB) {
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  // A and B must accept inbound for simultaneous dial (A026 dual-dial).
  harness->runtime_a->SetAcceptInbound(true);
  harness->runtime_b->SetAcceptInbound(true);

  // Topology: A↔I and B↔I only — no direct A↔B endpoints registered initially.
  // The introducer serves over the links A and B hold to it; its book entries for them open none.
  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("introducer", harness->ma_r)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint("introducer", harness->ma_r)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_r->RegisterEndpoint(harness->peer_id_a, harness->ma_a)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_r->RegisterEndpoint(harness->peer_id_b, harness->ma_b)));

  std::function<void()> shared_pump;
  auto pump_bridge = [&]() {
    if (shared_pump) {
      shared_pump();
    } else {
      harness->PumpAll();
    }
  };
  AmpPunchCoordinator punch_a(*harness->runtime_a);
  AmpPunchCoordinator punch_i(*harness->runtime_r);
  AmpPunchCoordinator punch_b(*harness->runtime_b);
  shared_pump = MakeTriplePunchPump(*harness);
  punch_a.SetLocalCandidateAddrs({harness->ma_a});
  punch_i.SetLocalCandidateAddrs({harness->ma_r});
  punch_b.SetLocalCandidateAddrs({harness->ma_b});
  punch_a.Start();
  punch_i.Start();
  punch_b.Start();

  // Warm A→I and B→I. Introducer should see both via SnapshotByPeerId after handshake.
  bool a_ready = false;
  bool b_ready = false;
  harness->runtime_a->EnsureAssociation("introducer", [&](pp::amp::LinkRoe r) { a_ready = static_cast<bool>(r); });
  harness->runtime_b->EnsureAssociation("introducer", [&](pp::amp::LinkRoe r) { b_ready = static_cast<bool>(r); });
  harness->PumpUntil([&] { return a_ready && b_ready; }, 2000);
  ASSERT_TRUE(a_ready);
  ASSERT_TRUE(b_ready);
  ASSERT_TRUE(harness->runtime_r->SnapshotByPeerId(harness->peer_id_a).handle.valid());
  ASSERT_TRUE(harness->runtime_r->SnapshotByPeerId(harness->peer_id_b).handle.valid());
  ASSERT_TRUE(harness->runtime_a->IsConnected("introducer"));
  ASSERT_TRUE(harness->runtime_b->IsConnected("introducer"));
  ASSERT_FALSE(harness->runtime_a->SnapshotByPeerId(harness->peer_id_b).handle.valid() &&
               harness->runtime_a->LinksOfPeer(harness->peer_id_b).size() > 0);

  auto punched = test::WhilePumping(
      [&] { return punch_a.TryColdPunch("introducer", harness->peer_id_b, {harness->ma_a}, 3000); }, pump_bridge);
  ASSERT_TRUE(static_cast<bool>(punched)) << punched.error().message;
  EXPECT_TRUE(punched->ok) << punched->error;
  EXPECT_FALSE(punched->winner_multiaddr.empty());

  harness->PumpUntil(
      [&] {
        return harness->runtime_a->SnapshotByPeerId(harness->peer_id_b).handle.valid() &&
               harness->runtime_b->SnapshotByPeerId(harness->peer_id_a).handle.valid() &&
               harness->runtime_a->LinksOfPeer(harness->peer_id_b).size() >= 1 &&
               harness->runtime_b->LinksOfPeer(harness->peer_id_a).size() >= 1;
      },
      5000);
  // A026: at most one Connected link per PeerId after dual-dial election.
  EXPECT_TRUE(harness->runtime_a->SnapshotByPeerId(harness->peer_id_b).handle.valid());
  EXPECT_TRUE(harness->runtime_b->SnapshotByPeerId(harness->peer_id_a).handle.valid());
  EXPECT_EQ(harness->runtime_a->LinksOfPeer(harness->peer_id_b).size(), 1u);
  EXPECT_EQ(harness->runtime_b->LinksOfPeer(harness->peer_id_a).size(), 1u);
  // L3.25b: initiator address-book upsert — soft migration IsDialable(peer_id) on the dialer.
  EXPECT_TRUE(harness->runtime_a->GetLinkSnapshot(harness->peer_id_b).has_endpoint);
  // Each side's burst connected and ended its job keeping what it booked: the winner's address, booked just before the
  // end, stays (docs/PEER_REACH.md § 4.2b).
  EXPECT_EQ(JobBookings::Of(*harness->runtime_a)->JobsOn(harness->peer_id_b), 0U);
  EXPECT_EQ(JobBookings::Of(*harness->runtime_b)->JobsOn(harness->peer_id_a), 0U);
  EXPECT_TRUE(harness->runtime_b->PreferredMultiaddr(harness->peer_id_a).has_value());

  punch_a.Stop();
  punch_i.Stop();
  punch_b.Stop();
}

// The target answers a punch only for initiators its audience allows — answering hands the initiator our candidates and
// a burst from our IP.
TEST(AmpPunchCoordinatorTest, TargetDeclinesAnInitiatorOutsideItsAudience) {
  PunchExpiryStageFixture f;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&f));
  auto& harness = *f.harness;
  AmpPunchCoordinator punch_a(*harness.runtime_a);
  AmpPunchCoordinator punch_i(*harness.runtime_r);
  AmpPunchCoordinator punch_b(*harness.runtime_b);
  punch_a.SetLocalCandidateAddrs({harness.ma_a});
  punch_i.SetLocalCandidateAddrs({harness.ma_r});
  punch_b.SetLocalCandidateAddrs({harness.ma_b});
  AddressDisclosureGate b_audience;
  AddressDisclosurePolicy strangers_only;
  strangers_only.audience = DirectAudience::Contacts; // A is not one of B's contacts
  b_audience.Publish(strangers_only);
  punch_b.SetAddressDisclosure(&b_audience);
  punch_a.Start();
  punch_i.Start();
  punch_b.Start();
  ASSERT_TRUE(f.AssocAAndBToIntroducer());

  auto declined =
      test::WhilePumping([&] { return punch_a.TryColdPunch("introducer", harness.peer_id_b, {harness.ma_a}, 3000); },
                         MakeTriplePunchPump(harness));
  ASSERT_FALSE(declined) << "B answered a stranger's punch";
  EXPECT_EQ(declined.error().GetCode(), AmpPunchCoordinator::Err::Declined)
      << "the introducer passes B's decline on, by its code: " << declined.error().message;
  EXPECT_EQ(harness.runtime_a->LinksOfPeer(harness.peer_id_b).size(), 0u);

  AddressDisclosurePolicy with_a = strangers_only;
  with_a.contacts.insert(harness.peer_id_a);
  b_audience.Publish(with_a);
  auto punched =
      test::WhilePumping([&] { return punch_a.TryColdPunch("introducer", harness.peer_id_b, {harness.ma_a}, 3000); },
                         MakeTriplePunchPump(harness));
  ASSERT_TRUE(static_cast<bool>(punched)) << punched.error().message;
  EXPECT_TRUE(punched->ok) << punched->error;

  punch_a.Stop();
  punch_i.Stop();
  punch_b.Stop();
}

// The initiator punches only toward a target inside its own audience: toward one outside it, a cold punch and a
// signaling burst are refused as OutsideAudience before anything is sent, and no link to the target comes up. A cold
// punch toward the same target as a third party is not held.
TEST(AmpPunchCoordinatorTest, AnInitiatorPunchesNoTargetOutsideItsAudience) {
  PunchExpiryStageFixture f;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&f));
  auto& harness = *f.harness;
  AmpPunchCoordinator punch_a(*harness.runtime_a);
  AmpPunchCoordinator punch_i(*harness.runtime_r);
  AmpPunchCoordinator punch_b(*harness.runtime_b);
  punch_a.SetLocalCandidateAddrs({harness.ma_a});
  punch_i.SetLocalCandidateAddrs({harness.ma_r});
  punch_b.SetLocalCandidateAddrs({harness.ma_b});
  AddressDisclosureGate a_audience;
  AddressDisclosurePolicy contacts_only;
  contacts_only.audience = DirectAudience::Contacts; // B is not one of A's contacts
  a_audience.Publish(contacts_only);
  punch_a.SetAddressDisclosure(&a_audience);
  punch_a.Start();
  punch_i.Start();
  punch_b.Start();
  ASSERT_TRUE(f.AssocAAndBToIntroducer());

  auto refused =
      test::WhilePumping([&] { return punch_a.TryColdPunch("introducer", harness.peer_id_b, {harness.ma_a}, 3000); },
                         MakeTriplePunchPump(harness));
  ASSERT_FALSE(refused) << "A punched toward B";
  EXPECT_EQ(refused.error().GetCode(), AmpPunchCoordinator::Err::OutsideAudience) << refused.error().message;

  std::optional<AmpPunchCoordinator::PunchRoe> burst;
  punch_a.Client().TrySignalingPunchBurstAsync({harness.ma_b},
                                               [&](AmpPunchCoordinator::PunchRoe r) { burst = std::move(r); });
  harness.PumpUntil([&] { return burst.has_value(); }, 200);
  ASSERT_TRUE(burst.has_value());
  ASSERT_FALSE(*burst) << "A burst at B";
  EXPECT_EQ(burst->error().GetCode(), AmpPunchCoordinator::Err::OutsideAudience) << burst->error().message;
  for (int i = 0; i < 200; ++i) {
    harness.PumpAll();
  }
  EXPECT_EQ(harness.runtime_a->LinksOfPeer(harness.peer_id_b).size(), 0u);
  EXPECT_EQ(harness.runtime_b->LinksOfPeer(harness.peer_id_a).size(), 0u);

  // B as a third party (a hop the caller reaches for its own needs): the audience does not hold the punch.
  auto punched = test::WhilePumping(
      [&] {
        // As TryColdPunch, for a third party: the async form told here, waited for off the pump.
        auto answer = std::make_shared<std::promise<AmpPunchCoordinator::PunchRoe>>();
        punch_a.TryColdPunchAsync(
            "introducer", harness.peer_id_b, {harness.ma_a},
            [answer](AmpPunchCoordinator::PunchRoe r) { answer->set_value(std::move(r)); }, 3000,
            PeerReachRole::ThirdParty);
        return answer->get_future().get();
      },
      MakeTriplePunchPump(harness));
  ASSERT_TRUE(static_cast<bool>(punched)) << punched.error().message;
  EXPECT_TRUE(punched->ok) << punched->error;

  punch_a.Stop();
  punch_i.Stop();
  punch_b.Stop();
}

// A target only (the introducer switched off): a connect is refused as target unknown — the initiator asks another
// introducer — and its target role is unchanged.
TEST(AmpPunchCoordinatorTest, AnIntroducerSwitchedOffRefusesAConnectAndStaysATarget) {
  PunchExpiryStageFixture f;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&f));
  auto& harness = *f.harness;
  AmpPunchCoordinator punch_a(*harness.runtime_a);
  AmpPunchCoordinator punch_i(*harness.runtime_r);
  AmpPunchCoordinator punch_b(*harness.runtime_b);
  punch_a.SetLocalCandidateAddrs({harness.ma_a});
  punch_i.SetLocalCandidateAddrs({harness.ma_r});
  punch_b.SetLocalCandidateAddrs({harness.ma_b});
  EXPECT_TRUE(punch_i.Introduces()) << "on by default";
  punch_i.SetIntroducer(false);
  punch_b.SetIntroducer(false);
  punch_a.Start();
  punch_i.Start();
  punch_b.Start();
  ASSERT_TRUE(f.AssocAAndBToIntroducer());

  auto refused =
      test::WhilePumping([&] { return punch_a.TryColdPunch("introducer", harness.peer_id_b, {harness.ma_a}, 3000); },
                         MakeTriplePunchPump(harness));
  ASSERT_FALSE(refused) << "an introducer switched off introduced A";
  EXPECT_EQ(refused.error().GetCode(), AmpPunchCoordinator::Err::TargetUnknown)
      << "a code an initiator walks on from: " << refused.error().message;
  EXPECT_NE(refused.error().message.find("introduces no one"), std::string::npos) << refused.error().message;
  EXPECT_EQ(harness.runtime_a->LinksOfPeer(harness.peer_id_b).size(), 0u);

  // B introduces no one either, and is still a target.
  punch_i.SetIntroducer(true);
  auto punched =
      test::WhilePumping([&] { return punch_a.TryColdPunch("introducer", harness.peer_id_b, {harness.ma_a}, 3000); },
                         MakeTriplePunchPump(harness));
  ASSERT_TRUE(static_cast<bool>(punched)) << punched.error().message;
  EXPECT_TRUE(punched->ok) << punched->error;

  punch_a.Stop();
  punch_i.Stop();
  punch_b.Stop();
}

// The introducer introduces the PeerId asked for, over a link whose remote is that PeerId: a connect naming another of
// its keys for the target — one its own book resolves to the target's link — is refused as target unknown, and no
// link between A and B comes up.
TEST(AmpPunchCoordinatorTest, AnIntroducerRefusesATargetNamedByAnotherKeyForItsLink) {
  PunchExpiryStageFixture f;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&f));
  auto& harness = *f.harness;
  ASSERT_TRUE(static_cast<bool>(harness.runtime_r->RegisterEndpoint("target-key", harness.ma_b)));
  AmpPunchCoordinator punch_a(*harness.runtime_a);
  AmpPunchCoordinator punch_i(*harness.runtime_r);
  AmpPunchCoordinator punch_b(*harness.runtime_b);
  punch_a.SetLocalCandidateAddrs({harness.ma_a});
  punch_i.SetLocalCandidateAddrs({harness.ma_r});
  punch_b.SetLocalCandidateAddrs({harness.ma_b});
  punch_a.Start();
  punch_i.Start();
  punch_b.Start();
  ASSERT_TRUE(f.AssocAAndBToIntroducer());
  // The introducer's book names B's link by that key too: the case is real.
  const std::optional<pp::amp::LinkHandle> by_key = harness.runtime_r->ConnectedLinkFor("target-key");
  ASSERT_TRUE(by_key.has_value());
  ASSERT_EQ(harness.runtime_r->SnapshotOf(*by_key)->peer_id, harness.peer_id_b);

  auto refused =
      test::WhilePumping([&] { return punch_a.TryColdPunch("introducer", "target-key", {harness.ma_a}, 3000); },
                         MakeTriplePunchPump(harness));
  ASSERT_FALSE(refused) << "the introducer introduced B under another key";
  EXPECT_EQ(refused.error().GetCode(), AmpPunchCoordinator::Err::TargetUnknown) << refused.error().message;
  for (int i = 0; i < 200; ++i) {
    harness.PumpAll();
  }
  EXPECT_EQ(harness.runtime_a->LinksOfPeer(harness.peer_id_b).size(), 0u);
  EXPECT_EQ(harness.runtime_b->LinksOfPeer(harness.peer_id_a).size(), 0u);

  // By its PeerId, the same target is introduced.
  auto punched =
      test::WhilePumping([&] { return punch_a.TryColdPunch("introducer", harness.peer_id_b, {harness.ma_a}, 3000); },
                         MakeTriplePunchPump(harness));
  ASSERT_TRUE(static_cast<bool>(punched)) << punched.error().message;
  EXPECT_TRUE(punched->ok) << punched->error;

  punch_a.Stop();
  punch_i.Stop();
  punch_b.Stop();
}

// The initiator's sync leads with the target's endpoint as the introducer's link to it sees it: a target whose own
// candidates reach nowhere is still punched to.
TEST(AmpPunchCoordinatorTest, TheSyncLeadsWithTheTargetEndpointTheIntroducersLinkSees) {
  PunchExpiryStageFixture f;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&f));
  auto& harness = *f.harness;
  AmpPunchCoordinator punch_a(*harness.runtime_a);
  AmpPunchCoordinator punch_i(*harness.runtime_r);
  AmpPunchCoordinator punch_b(*harness.runtime_b);
  punch_a.SetLocalCandidateAddrs({harness.ma_a});
  punch_i.SetLocalCandidateAddrs({harness.ma_r});
  punch_b.SetLocalCandidateAddrs({f.blackhole_b});
  punch_a.Start();
  punch_i.Start();
  punch_b.Start();
  ASSERT_TRUE(f.AssocAAndBToIntroducer());

  auto punched =
      test::WhilePumping([&] { return punch_a.TryColdPunch("introducer", harness.peer_id_b, {harness.ma_a}, 3000); },
                         MakeTriplePunchPump(harness));
  ASSERT_TRUE(static_cast<bool>(punched)) << punched.error().message;
  EXPECT_TRUE(punched->ok) << punched->error;
  EXPECT_NE(punched->winner_multiaddr, f.blackhole_b);

  punch_a.Stop();
  punch_i.Stop();
  punch_b.Stop();
}

TEST(AmpPunchCoordinatorTest, ContactIntroducerColdPunchConnectsAToB) {
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  harness->runtime_a->SetAcceptInbound(true);
  harness->runtime_b->SetAcceptInbound(true);

  // Contact-style introducer: register I under its PeerId (not a seed alias).
  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint(harness->peer_id_r, harness->ma_r)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint(harness->peer_id_r, harness->ma_r)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_r->RegisterEndpoint(harness->peer_id_a, harness->ma_a)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_r->RegisterEndpoint(harness->peer_id_b, harness->ma_b)));

  std::function<void()> shared_pump;
  auto pump_bridge = [&]() {
    if (shared_pump) {
      shared_pump();
    } else {
      harness->PumpAll();
    }
  };
  AmpPunchCoordinator punch_a(*harness->runtime_a);
  AmpPunchCoordinator punch_i(*harness->runtime_r);
  AmpPunchCoordinator punch_b(*harness->runtime_b);
  shared_pump = MakeTriplePunchPump(*harness);
  punch_a.SetLocalCandidateAddrs({harness->ma_a});
  punch_i.SetLocalCandidateAddrs({harness->ma_r});
  punch_b.SetLocalCandidateAddrs({harness->ma_b});
  punch_a.Start();
  punch_i.Start();
  punch_b.Start();

  bool a_ready = false;
  bool b_ready = false;
  harness->runtime_a->EnsureAssociation(harness->peer_id_r,
                                        [&](pp::amp::LinkRoe r) { a_ready = static_cast<bool>(r); });
  harness->runtime_b->EnsureAssociation(harness->peer_id_r,
                                        [&](pp::amp::LinkRoe r) { b_ready = static_cast<bool>(r); });
  harness->PumpUntil([&] { return a_ready && b_ready; }, 2000);
  ASSERT_TRUE(a_ready);
  ASSERT_TRUE(b_ready);

  const auto contact_ids = std::vector<std::string>{harness->peer_id_r};
  const auto seed_ids = std::vector<std::string>{};
  auto intro = PickPunchIntroducer(
      contact_ids, seed_ids, harness->peer_id_b,
      [&](const std::string& id) { return harness->runtime_a->GetLinkSnapshot(id).has_endpoint; },
      [&](const std::string& id) { return harness->runtime_a->IsConnected(id); });
  ASSERT_TRUE(intro.has_value());
  EXPECT_EQ(*intro, harness->peer_id_r);

  auto punched = test::WhilePumping(
      [&] { return punch_a.TryColdPunch(*intro, harness->peer_id_b, {harness->ma_a}, 3000); }, pump_bridge);
  ASSERT_TRUE(static_cast<bool>(punched)) << punched.error().message;
  EXPECT_TRUE(punched->ok) << punched->error;
  EXPECT_TRUE(harness->runtime_a->GetLinkSnapshot(harness->peer_id_b).has_endpoint);

  punch_a.Stop();
  punch_i.Stop();
  punch_b.Stop();
}

/**
 * L3.25 gap: simultaneous dual-dial (A026) under ACP — both sides accept inbound;
 * first authenticated PeerLink wins; loser burst aliases must not leave a second
 * Connected Session for the same PeerId (A027 parent-only drop).
 */
TEST(AmpPunchCoordinatorTest, DualDialRaceElectsSingleConnectedSession) {
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  harness->runtime_a->SetAcceptInbound(true);
  harness->runtime_b->SetAcceptInbound(true);

  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("introducer", harness->ma_r)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint("introducer", harness->ma_r)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_r->RegisterEndpoint(harness->peer_id_a, harness->ma_a)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_r->RegisterEndpoint(harness->peer_id_b, harness->ma_b)));

  std::function<void()> shared_pump;
  auto pump_bridge = [&]() {
    if (shared_pump) {
      shared_pump();
    } else {
      harness->PumpAll();
    }
  };
  AmpPunchCoordinator punch_a(*harness->runtime_a);
  AmpPunchCoordinator punch_i(*harness->runtime_r);
  AmpPunchCoordinator punch_b(*harness->runtime_b);
  shared_pump = MakeTriplePunchPump(*harness);
  punch_a.SetLocalCandidateAddrs({harness->ma_a});
  punch_i.SetLocalCandidateAddrs({harness->ma_r});
  punch_b.SetLocalCandidateAddrs({harness->ma_b});
  LinkEventLog events;
  events.Watch(*harness->runtime_a, "A", harness->clock);
  events.Watch(*harness->runtime_b, "B", harness->clock);
  punch_a.Start();
  punch_i.Start();
  punch_b.Start();

  bool a_ready = false;
  bool b_ready = false;
  harness->runtime_a->EnsureAssociation("introducer", [&](pp::amp::LinkRoe r) { a_ready = static_cast<bool>(r); });
  harness->runtime_b->EnsureAssociation("introducer", [&](pp::amp::LinkRoe r) { b_ready = static_cast<bool>(r); });
  harness->PumpUntil([&] { return a_ready && b_ready; }, 2000);
  ASSERT_TRUE(a_ready);
  ASSERT_TRUE(b_ready);

  auto punched = test::WhilePumping(
      [&] { return punch_a.TryColdPunch("introducer", harness->peer_id_b, {harness->ma_a}, 3000); }, pump_bridge);
  ASSERT_TRUE(static_cast<bool>(punched)) << punched.error().message;
  EXPECT_TRUE(punched->ok) << punched->error;

  harness->PumpUntil(
      [&] {
        return harness->runtime_a->LinksOfPeer(harness->peer_id_b).size() >= 1 &&
               harness->runtime_b->LinksOfPeer(harness->peer_id_a).size() >= 1;
      },
      5000);
  // Extra pumps so A026 ScheduleDropLink can retire the dual-dial loser.
  for (int i = 0; i < 40; ++i) {
    harness->PumpAll();
  }

  EXPECT_EQ(harness->runtime_a->LinksOfPeer(harness->peer_id_b).size(), 1u) << events.Text();
  EXPECT_EQ(harness->runtime_b->LinksOfPeer(harness->peer_id_a).size(), 1u) << events.Text();

  // Winner may live under peer_id or a provisional punch:burst:* key after A026 elect —
  // only one Connected Session per PeerId either way.
  const auto link_a = harness->runtime_a->SnapshotByPeerId(harness->peer_id_b);
  const auto link_b = harness->runtime_b->SnapshotByPeerId(harness->peer_id_a);
  ASSERT_TRUE(link_a.handle.valid());
  ASSERT_TRUE(link_b.handle.valid());
  EXPECT_EQ(link_a.base.phase, pp::amp::PeerLinkPhase::Connected);
  EXPECT_EQ(link_b.base.phase, pp::amp::PeerLinkPhase::Connected);

  punch_a.Stop();
  punch_i.Stop();
  punch_b.Stop();
}

/**
 * Staged coverage for SyncWindowExpiry (Windows SEH bisect). Keep the end-to-end test below.
 *
 * 1 AssocAAndBToIntroducerOnly
 * 2 PunchCoordinatorsStartWithBlackholeAddrs
 * 3 OpenPunchChannelToIntroducer
 * 4 IntroducerOpensPunchChannelToTarget
 * 5 RegisterBlackholePeerAddrsWithoutBurst
 * 6 BurstDialBlackholeAlone (no mux callback on stack)
 * 7 BurstDialAfterDeferredDrain (PostStrand-shaped)
 * 8 SyncWindowExpiryReturnsPunchFailed (full TryColdPunch)
 */

TEST(AmpPunchCoordinatorTest, Stage1_AssocAAndBToIntroducerOnly) {
  PunchExpiryStageFixture fx;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&fx));
  ASSERT_TRUE(fx.AssocAAndBToIntroducer());
  EXPECT_TRUE(fx.harness->runtime_a->IsConnected("introducer"));
  EXPECT_TRUE(fx.harness->runtime_b->IsConnected("introducer"));
  EXPECT_FALSE(fx.harness->runtime_a->IsConnected(fx.harness->peer_id_b));
  EXPECT_EQ(fx.harness->runtime_a->LinksOfPeer(fx.harness->peer_id_b).size(), 0u);
}

TEST(AmpPunchCoordinatorTest, Stage2_PunchCoordinatorsStartWithBlackholeAddrs) {
  PunchExpiryStageFixture fx;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&fx));
  ASSERT_TRUE(fx.AssocAAndBToIntroducer());

  AmpPunchCoordinator punch_a(*fx.harness->runtime_a);
  AmpPunchCoordinator punch_i(*fx.harness->runtime_r);
  AmpPunchCoordinator punch_b(*fx.harness->runtime_b);
  punch_a.SetLocalCandidateAddrs({fx.blackhole_a});
  punch_i.SetLocalCandidateAddrs({fx.harness->ma_r});
  punch_b.SetLocalCandidateAddrs({fx.blackhole_b});
  punch_a.Start();
  punch_i.Start();
  punch_b.Start();
  EXPECT_TRUE(punch_a.IsStarted());
  EXPECT_TRUE(punch_i.IsStarted());
  EXPECT_TRUE(punch_b.IsStarted());
  ASSERT_EQ(punch_a.LocalCandidateAddrs().size(), 1u);
  EXPECT_EQ(punch_a.LocalCandidateAddrs().front(), fx.blackhole_a);
  ASSERT_EQ(punch_b.LocalCandidateAddrs().size(), 1u);
  EXPECT_EQ(punch_b.LocalCandidateAddrs().front(), fx.blackhole_b);
  punch_a.Stop();
  punch_i.Stop();
  punch_b.Stop();
}

TEST(AmpPunchCoordinatorTest, Stage3_OpenPunchChannelToIntroducer) {
  PunchExpiryStageFixture fx;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&fx));
  ASSERT_TRUE(fx.AssocAAndBToIntroducer());

  AmpPunchCoordinator punch_i(*fx.harness->runtime_r);
  punch_i.Start();

  SettledWait<uint32_t, Error> wait;
  auto policy = pp::amp::ControlJsonChannelPolicy(std::chrono::milliseconds{2000});
  policy.read_once = false;
  fx.harness->runtime_a->OpenChannel("introducer", kAmpPunchProtocolId, policy, [wait](pp::amp::ChannelRoe ch) {
    if (ch) {
      wait.Finish(*ch);
    } else {
      wait.Finish(Error(ch.error().message));
    }
  });
  fx.harness->PumpUntil([&] { return wait.IsSettled(); }, 2000);
  auto opened = wait.Wait(std::chrono::milliseconds(1), Error("punch channel open timed out"));
  ASSERT_TRUE(static_cast<bool>(opened)) << opened.error().message;
  EXPECT_NE(*opened, 0u);
  punch_i.Stop();
}

TEST(AmpPunchCoordinatorTest, Stage4_IntroducerOpensPunchChannelToTarget) {
  PunchExpiryStageFixture fx;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&fx));
  ASSERT_TRUE(fx.AssocAAndBToIntroducer());

  AmpPunchCoordinator punch_b(*fx.harness->runtime_b);
  punch_b.SetLocalCandidateAddrs({fx.blackhole_b});
  punch_b.Start();

  SettledWait<uint32_t, Error> wait;
  auto policy = pp::amp::ControlJsonChannelPolicy(std::chrono::milliseconds{2000});
  policy.read_once = false;
  fx.harness->runtime_r->OpenChannel(fx.harness->peer_id_b, kAmpPunchProtocolId, policy,
                                     [wait](pp::amp::ChannelRoe ch) {
                                       if (ch) {
                                         wait.Finish(*ch);
                                       } else {
                                         wait.Finish(Error(ch.error().message));
                                       }
                                     });
  fx.harness->PumpUntil([&] { return wait.IsSettled(); }, 2000);
  auto opened = wait.Wait(std::chrono::milliseconds(1), Error("introducer→target punch channel timed out"));
  ASSERT_TRUE(static_cast<bool>(opened)) << opened.error().message;
  EXPECT_NE(*opened, 0u);
  punch_b.Stop();
}

TEST(AmpPunchCoordinatorTest, Stage5_RegisterBlackholePeerAddrsWithoutBurst) {
  PunchExpiryStageFixture fx;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&fx));
  ASSERT_TRUE(fx.AssocAAndBToIntroducer());

  // Mirror sync-handler bookkeeping: RegisterEndpoint under PeerId, no dial yet.
  ASSERT_TRUE(static_cast<bool>(fx.harness->runtime_a->RegisterEndpoint(fx.harness->peer_id_b, fx.blackhole_b)));
  EXPECT_TRUE(fx.harness->runtime_a->GetLinkSnapshot(fx.harness->peer_id_b).has_endpoint);
  auto pref = fx.harness->runtime_a->PreferredMultiaddr(fx.harness->peer_id_b);
  ASSERT_TRUE(pref.has_value());
  EXPECT_EQ(*pref, fx.blackhole_b);
  EXPECT_FALSE(fx.harness->runtime_a->IsConnected(fx.harness->peer_id_b));
}

TEST(AmpPunchCoordinatorTest, Stage6_BurstDialBlackholeAlone) {
  PunchExpiryStageFixture fx;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&fx));
  ASSERT_TRUE(fx.AssocAAndBToIntroducer());

  // Critical isolation: AmpRuntime::BurstDial with no ChannelMux frame on the stack.
  std::optional<pp::amp::BurstDialResult> done;
  fx.harness->runtime_a->BurstDial({fx.blackhole_b}, std::chrono::milliseconds(200),
                                   [&](pp::amp::BurstDialResult r) { done = std::move(r); });
  for (size_t i = 0; i < 80 && !done; ++i) {
    fx.PumpAll();
    fx.harness->clock->Advance(5);
  }
  ASSERT_TRUE(done.has_value());
  EXPECT_FALSE(done->ok);
  EXPECT_FALSE(done->error.empty()) << "expected dial/window failure message";
  EXPECT_TRUE(done->error.find("timed out") != std::string::npos ||
              done->error.find("window expired") != std::string::npos ||
              done->error.find("punch burst") != std::string::npos || done->error.find("dial") != std::string::npos)
      << done->error;
  EXPECT_FALSE(fx.harness->runtime_a->IsConnected(fx.harness->peer_id_b));
  EXPECT_EQ(fx.harness->runtime_a->LinksOfPeer(fx.harness->peer_id_b).size(), 0u);
}

TEST(AmpPunchCoordinatorTest, Stage7_BurstDialAfterDeferredDrain) {
  PunchExpiryStageFixture fx;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&fx));
  ASSERT_TRUE(fx.AssocAAndBToIntroducer());

  // Mirrors PostStrand: queue burst work, then drain via pump — never under mux.
  std::optional<pp::amp::BurstDialResult> done;
  fx.harness->runtime_a->PostToIo([&] {
    fx.harness->runtime_a->BurstDial({fx.blackhole_b}, std::chrono::milliseconds(200),
                                     [&](pp::amp::BurstDialResult r) { done = std::move(r); });
  });
  for (size_t i = 0; i < 80 && !done; ++i) {
    fx.PumpAll();
    fx.harness->clock->Advance(5);
  }
  ASSERT_TRUE(done.has_value());
  EXPECT_FALSE(done->ok);
  EXPECT_FALSE(done->error.empty()) << done->error;
  EXPECT_FALSE(fx.harness->runtime_a->IsConnected(fx.harness->peer_id_b));
}

/**
 * Cold punch A → B via introducer I where both peers report only unreachable ("blackhole")
 * candidates. With `a_b_reachable` false A and B cannot reach each other at all; true leaves the
 * endpoints the introducer observes for them reachable.
 */
struct BlackholePunchOutcome {
  AmpPunchCoordinator::PunchRoe punched = AmpPunchCoordinator::PunchRoe::error(
      AmpPunchCoordinator::Failure::Of(AmpPunchCoordinator::Err::PunchFailed, "not run"));
  bool a_connected_to_b = false;
  std::string events;
};

BlackholePunchOutcome RunBlackholeCandidatePunch(const bool a_b_reachable) {
  BlackholePunchOutcome out;
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  EXPECT_TRUE(static_cast<bool>(created)) << created.error().message;
  if (!created) {
    return out;
  }
  auto harness = std::move(*created);
  harness->runtime_a->SetAcceptInbound(true);
  harness->runtime_b->SetAcceptInbound(true);
  EXPECT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("introducer", harness->ma_r)));
  EXPECT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint("introducer", harness->ma_r)));
  EXPECT_TRUE(static_cast<bool>(harness->runtime_r->RegisterEndpoint(harness->peer_id_a, harness->ma_a)));
  EXPECT_TRUE(static_cast<bool>(harness->runtime_r->RegisterEndpoint(harness->peer_id_b, harness->ma_b)));
  const std::string blackhole_a = "/ip4/192.0.2.1/udp/1/adp/2/p2p/" + harness->peer_id_a;
  const std::string blackhole_b = "/ip4/192.0.2.1/udp/1/adp/2/p2p/" + harness->peer_id_b;

  std::function<void()> shared_pump;
  auto pump_bridge = [&]() {
    if (shared_pump) {
      shared_pump();
    } else {
      harness->PumpAll();
    }
  };
  AmpPunchCoordinator punch_a(*harness->runtime_a);
  AmpPunchCoordinator punch_i(*harness->runtime_r);
  AmpPunchCoordinator punch_b(*harness->runtime_b);
  shared_pump = MakeTriplePunchPump(*harness);
  punch_a.SetLocalCandidateAddrs({blackhole_a});
  punch_i.SetLocalCandidateAddrs({harness->ma_r});
  punch_b.SetLocalCandidateAddrs({blackhole_b});
  LinkEventLog events;
  events.Watch(*harness->runtime_a, "A", harness->clock);
  events.Watch(*harness->runtime_b, "B", harness->clock);
  punch_a.Start();
  punch_i.Start();
  punch_b.Start();

  bool a_ready = false;
  bool b_ready = false;
  harness->runtime_a->EnsureAssociation("introducer", [&](pp::amp::LinkRoe r) { a_ready = static_cast<bool>(r); });
  harness->runtime_b->EnsureAssociation("introducer", [&](pp::amp::LinkRoe r) { b_ready = static_cast<bool>(r); });
  harness->PumpUntil([&] { return a_ready && b_ready; }, 2000);
  EXPECT_TRUE(a_ready && b_ready);
  EXPECT_FALSE(harness->runtime_a->IsConnected(harness->peer_id_b));
  if (!a_b_reachable) {
    harness->io_a->SetUnreachable(harness->addr_b, true);
    harness->io_b->SetUnreachable(harness->addr_a, true);
  }

  out.punched = test::WhilePumping(
      [&] { return punch_a.TryColdPunch("introducer", harness->peer_id_b, {blackhole_a}, a_b_reachable ? 2000 : 200); },
      pump_bridge);
  out.a_connected_to_b = harness->runtime_a->LinksOfPeer(harness->peer_id_b).size() > 0;
  out.events = events.Text();
  punch_a.Stop();
  punch_i.Stop();
  punch_b.Stop();
  return out;
}

/**
 * A punch that lands nowhere (A and B cannot reach each other), A's candidates naming a third peer beside A: B's burst
 * books A alone, the offer's initiator, and puts its book back when it ends without A (docs/PEER_REACH.md § 4.2b).
 */
TEST(AmpPunchCoordinatorTest, ATargetBooksTheInitiatorAloneAndPutsItsBookBack) {
  const std::string third = "QmYyQSo1c1Ym7orWxLYvCrM2EmxFTANf8wXmmE7DWjhx5N";
  PunchExpiryStageFixture f;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&f));
  auto& harness = *f.harness;
  AmpPunchCoordinator punch_a(*harness.runtime_a);
  AmpPunchCoordinator punch_i(*harness.runtime_r);
  AmpPunchCoordinator punch_b(*harness.runtime_b);
  punch_i.SetLocalCandidateAddrs({harness.ma_r});
  punch_b.SetLocalCandidateAddrs({f.blackhole_b});
  punch_a.Start();
  punch_i.Start();
  punch_b.Start();
  ASSERT_TRUE(f.AssocAAndBToIntroducer());
  harness.io_a->SetUnreachable(harness.addr_b, true);
  harness.io_b->SetUnreachable(harness.addr_a, true);
  const std::string third_addr = "/ip4/192.0.2.7/udp/1/adp/2/p2p/" + third;

  const std::shared_ptr<JobBookings> b_bookings = JobBookings::Of(*harness.runtime_b);
  bool b_booked_a = false; // B's burst ran
  auto punched = test::WhilePumping(
      [&] { return punch_a.TryColdPunch("introducer", harness.peer_id_b, {f.blackhole_a, third_addr}, 200); },
      [&] {
        harness.PumpAll();
        b_booked_a = b_booked_a || b_bookings->JobsOn(harness.peer_id_a) > 0;
      });
  ASSERT_FALSE(punched);
  harness.PumpUntil([&] { return b_bookings->JobsOn(harness.peer_id_a) == 0; }, 2000); // B's burst ends
  EXPECT_TRUE(b_booked_a);
  EXPECT_EQ(b_bookings->JobsOn(harness.peer_id_a), 0U);
  EXPECT_EQ(harness.runtime_b->PreferredMultiaddr(third), std::nullopt) << "a peer the burst was not for";
  EXPECT_EQ(harness.runtime_b->PreferredMultiaddr(harness.peer_id_a), std::nullopt) << "put back: B had no key for A";
  punch_a.Stop();
  punch_i.Stop();
  punch_b.Stop();
}

/**
 * The same punch from the initiator's side, B's candidates naming a third peer beside B: A's burst on the
 * introducer's sync books B alone, the target, and puts its book back when it ends without B.
 */
TEST(AmpPunchCoordinatorTest, AnInitiatorBooksTheTargetAloneAndPutsItsBookBack) {
  const std::string third = "QmYyQSo1c1Ym7orWxLYvCrM2EmxFTANf8wXmmE7DWjhx5N";
  const std::string third_addr = "/ip4/192.0.2.7/udp/1/adp/2/p2p/" + third;
  PunchExpiryStageFixture f;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&f));
  auto& harness = *f.harness;
  AmpPunchCoordinator punch_a(*harness.runtime_a);
  AmpPunchCoordinator punch_i(*harness.runtime_r);
  AmpPunchCoordinator punch_b(*harness.runtime_b);
  punch_i.SetLocalCandidateAddrs({harness.ma_r});
  punch_b.SetLocalCandidateAddrs({f.blackhole_b, third_addr});
  punch_a.Start();
  punch_i.Start();
  punch_b.Start();
  ASSERT_TRUE(f.AssocAAndBToIntroducer());
  harness.io_a->SetUnreachable(harness.addr_b, true);
  harness.io_b->SetUnreachable(harness.addr_a, true);

  const std::shared_ptr<JobBookings> a_bookings = JobBookings::Of(*harness.runtime_a);
  bool a_booked_b = false; // A's burst ran
  std::vector<std::string> booked_for_b;
  auto punched =
      test::WhilePumping([&] { return punch_a.TryColdPunch("introducer", harness.peer_id_b, {f.blackhole_a}, 200); },
                         [&] {
                           harness.PumpAll();
                           if (a_bookings->JobsOn(harness.peer_id_b) > 0) {
                             a_booked_b = true;
                             booked_for_b = a_bookings->BookedOn(harness.peer_id_b);
                           }
                         });
  ASSERT_FALSE(punched);
  harness.PumpUntil([&] { return a_bookings->JobsOn(harness.peer_id_b) == 0; }, 2000); // A's burst ends
  EXPECT_TRUE(a_booked_b);
  EXPECT_FALSE(booked_for_b.empty());
  EXPECT_EQ(std::count(booked_for_b.begin(), booked_for_b.end(), third_addr), 0) << "B's key: B's addresses alone";
  EXPECT_EQ(a_bookings->JobsOn(harness.peer_id_b), 0U);
  EXPECT_EQ(harness.runtime_a->PreferredMultiaddr(third), std::nullopt) << "a peer the burst was not for";
  EXPECT_EQ(harness.runtime_a->PreferredMultiaddr(harness.peer_id_b), std::nullopt) << "put back: A had no key for B";
  punch_a.Stop();
  punch_i.Stop();
  punch_b.Stop();
}

/**
 * A signaling burst at B's addresses and a third peer's, B first, that lands nowhere: it books B alone, the peer its
 * first address names, and puts the book back when it ends without B.
 */
TEST(AmpPunchCoordinatorTest, ASignalingBurstBooksItsFirstPeerAloneAndPutsItsBookBack) {
  const std::string third = "QmYyQSo1c1Ym7orWxLYvCrM2EmxFTANf8wXmmE7DWjhx5N";
  const std::string third_addr = "/ip4/192.0.2.7/udp/1/adp/2/p2p/" + third;
  PunchExpiryStageFixture f;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&f));
  auto& harness = *f.harness;
  AmpPunchCoordinator punch_a(*harness.runtime_a);
  punch_a.Start();
  const std::shared_ptr<JobBookings> a_bookings = JobBookings::Of(*harness.runtime_a);
  std::optional<bool> landed;
  punch_a.TrySignalingPunchBurstAsync(
      {f.blackhole_b, third_addr}, [&](const AmpPunchCoordinator::PunchRoe& r) { landed = r && r->ok; }, 200);
  EXPECT_EQ(a_bookings->JobsOn(harness.peer_id_b), 0U) << "booked in the lane's turn, with the burst's start";
  harness.PumpUntil([&] { return a_bookings->JobsOn(harness.peer_id_b) == 1U || landed.has_value(); }, 2000);
  EXPECT_EQ(a_bookings->JobsOn(harness.peer_id_b), 1U);
  EXPECT_EQ(harness.runtime_a->PreferredMultiaddr(third), std::nullopt) << "a peer the burst was not for";
  harness.PumpUntil([&] { return landed.has_value(); }, 2000);
  ASSERT_EQ(landed, false);
  EXPECT_EQ(a_bookings->JobsOn(harness.peer_id_b), 0U);
  EXPECT_EQ(harness.runtime_a->PreferredMultiaddr(third), std::nullopt);
  EXPECT_EQ(harness.runtime_a->PreferredMultiaddr(harness.peer_id_b), std::nullopt) << "put back: A had no key for B";
  punch_a.Stop();
}

/** A signaling burst that lands: its job ends, and B's book keeps the address it landed at. */
TEST(AmpPunchCoordinatorTest, ASignalingBurstThatLandsEndsItsJobAndKeepsTheWinner) {
  PunchExpiryStageFixture f;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&f));
  auto& harness = *f.harness;
  AmpPunchCoordinator punch_a(*harness.runtime_a);
  punch_a.Start();
  const std::shared_ptr<JobBookings> a_bookings = JobBookings::Of(*harness.runtime_a);
  ASSERT_EQ(harness.runtime_a->PreferredMultiaddr(harness.peer_id_b), std::nullopt) << "A had no key for B";
  std::optional<AmpPunchCoordinator::PunchRoe> landed;
  punch_a.TrySignalingPunchBurstAsync({harness.ma_b}, [&](const AmpPunchCoordinator::PunchRoe& r) { landed = r; }, 500);
  harness.PumpUntil([&] { return landed.has_value(); }, 4000);
  ASSERT_TRUE(landed.has_value());
  ASSERT_TRUE(*landed) << landed->error().message;
  ASSERT_TRUE((*landed)->ok);
  EXPECT_EQ((*landed)->winner_multiaddr, harness.ma_b);
  harness.PumpUntil([&] { return a_bookings->JobsOn(harness.peer_id_b) == 0; }, 200);
  EXPECT_EQ(a_bookings->JobsOn(harness.peer_id_b), 0U);
  EXPECT_EQ(harness.runtime_a->PreferredMultiaddr(harness.peer_id_b).value_or(""), harness.ma_b) << "kept";
  punch_a.Stop();
}

/** A signaling burst whose coordinator stops before the lane's turn: it answers NotStarted and books nothing. */
TEST(AmpPunchCoordinatorTest, ASignalingBurstStoppedBeforeItsTurnBooksNothing) {
  PunchExpiryStageFixture f;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&f));
  auto& harness = *f.harness;
  AmpPunchCoordinator punch_a(*harness.runtime_a);
  punch_a.Start();
  const std::shared_ptr<JobBookings> a_bookings = JobBookings::Of(*harness.runtime_a);
  std::optional<AmpPunchCoordinator::PunchRoe> answered;
  punch_a.TrySignalingPunchBurstAsync(
      {f.blackhole_b}, [&](AmpPunchCoordinator::PunchRoe r) { answered = std::move(r); }, 200);
  punch_a.Stop();
  harness.PumpUntil([&] { return answered.has_value(); }, 2000);
  ASSERT_TRUE(answered.has_value());
  ASSERT_FALSE(static_cast<bool>(*answered));
  EXPECT_EQ(answered->error().GetCode(), AmpPunchCoordinator::Err::NotStarted);
  EXPECT_EQ(a_bookings->JobsOn(harness.peer_id_b), 0U);
  EXPECT_EQ(harness.runtime_a->PreferredMultiaddr(harness.peer_id_b), std::nullopt);
}

/**
 * L3.25 gap: sync-window expiry — A and B cannot reach each other, so the burst never auths within
 * the epoch → coded PunchFailed (caller falls through to circuit under H002).
 */
TEST(AmpPunchCoordinatorTest, SyncWindowExpiryReturnsPunchFailed) {
  const auto out = RunBlackholeCandidatePunch(/*a_b_reachable=*/false);
  ASSERT_FALSE(static_cast<bool>(out.punched));
  EXPECT_EQ(out.punched.error().GetCode(), AmpPunchCoordinator::Err::PunchFailed);
  const std::string& err = out.punched.error().message;
  EXPECT_TRUE(err.find("window expired") != std::string::npos || err.find("timed out") != std::string::npos ||
              err.find("punch burst") != std::string::npos || err.find("unreachable") != std::string::npos)
      << err;
  EXPECT_FALSE(out.a_connected_to_b);
}

// Neither peer knows a reachable address of its own (behind NAT, no seed dial-back yet); the
// introducer offers each the endpoint it observes for the other, and the punch lands.
TEST(AmpPunchCoordinatorTest, IntroducerObservedEndpointsLetThePunchLand) {
  const auto out = RunBlackholeCandidatePunch(/*a_b_reachable=*/true);
  ASSERT_TRUE(static_cast<bool>(out.punched)) << out.punched.error().message;
  EXPECT_TRUE(out.a_connected_to_b) << out.events;
}

} // namespace

TEST(AmpPunchCoordinatorTest, PublishPunchWinnerAddrsUpsertsPeerIdEndpoint) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  EXPECT_FALSE(harness->runtime_a->GetLinkSnapshot(harness->peer_id_b).has_endpoint);
  PublishPunchWinnerAddrs(*harness->runtime_a, harness->peer_id_b, harness->ma_b);
  EXPECT_TRUE(harness->runtime_a->GetLinkSnapshot(harness->peer_id_b).has_endpoint);
  ASSERT_TRUE(harness->runtime_a->PreferredMultiaddr(harness->peer_id_b).has_value());
  EXPECT_EQ(*harness->runtime_a->PreferredMultiaddr(harness->peer_id_b), harness->ma_b);
}

namespace {

/** A linked to B under the key "b", at B's own address. */
bool LinkAToB(pp::mesh::test::AmpMeshHarness& harness) {
  if (!harness.runtime_a->RegisterEndpoint("b", harness.ma_b)) {
    return false;
  }
  bool up = false;
  harness.runtime_a->EnsureAssociation("b", [&](pp::amp::LinkRoe r) { up = static_cast<bool>(r); });
  harness.PumpUntil([&] { return up; });
  return up && harness.runtime_a->IsConnectedToPeerId(harness.peer_id_b);
}

} // namespace

// A landed burst that names no address (its link came up at none given) publishes none: the book for the peer stays
// as it was, and the result names none.
TEST(AmpPunchCoordinatorTest, ALandedBurstNamingNoAddressPublishesNone) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  ASSERT_TRUE(LinkAToB(*harness));
  const std::string nobody = "/ip4/192.0.2.1/udp/1/adp/2/p2p/" + harness->peer_id_b;
  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint(harness->peer_id_b, nobody)));
  PunchBurstResult burst;
  burst.ok = true;
  PublishIfPunchConnected(*harness->runtime_a, harness->peer_id_b, burst);
  EXPECT_TRUE(burst.ok);
  EXPECT_EQ(burst.dialed, "") << "none named";
  EXPECT_EQ(harness->runtime_a->GetLinkSnapshot(harness->peer_id_b).multiaddr, nobody) << "the book as it was";
}

// A failed burst while a direct link to the peer stands counts as landed and names no address: the last one it
// dialled is not where the link stands.
TEST(AmpPunchCoordinatorTest, AFailedBurstBesideADirectLinkLandsNamingNoAddress) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  ASSERT_TRUE(LinkAToB(*harness));
  const std::string nobody = "/ip4/192.0.2.1/udp/1/adp/2/p2p/" + harness->peer_id_b;
  PunchBurstResult burst;
  burst.ok = false;
  burst.dialed = nobody;
  burst.error = "dial timed out";
  PublishIfPunchConnected(*harness->runtime_a, harness->peer_id_b, burst);
  EXPECT_TRUE(burst.ok) << "the direct link stands";
  EXPECT_EQ(burst.dialed, "");
  EXPECT_FALSE(harness->runtime_a->GetLinkSnapshot(harness->peer_id_b).has_endpoint) << "nothing booked for B";
}

// A landed burst that names no address, with no PeerId given, publishes none and books nothing: no address of it
// names the peer, and no other peer's link stands for it.
TEST(AmpPunchCoordinatorTest, ALandedBurstNamingNoAddressAndNoPeerPublishesNone) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  ASSERT_TRUE(LinkAToB(*harness));
  const std::string nobody = "/ip4/192.0.2.1/udp/1/adp/2/p2p/" + harness->peer_id_b;
  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint(harness->peer_id_b, nobody)));
  const auto before = harness->runtime_a->PreferredMultiaddr(harness->peer_id_b);
  PunchBurstResult burst;
  burst.ok = true;
  PublishIfPunchConnected(*harness->runtime_a, "", burst);
  EXPECT_TRUE(burst.ok);
  EXPECT_EQ(burst.dialed, "") << "none named";
  EXPECT_EQ(harness->runtime_a->PreferredMultiaddr(harness->peer_id_b), before) << "the book as it was";
  EXPECT_EQ(harness->runtime_a->GetLinkSnapshot(harness->peer_id_b).multiaddr, nobody);
  EXPECT_FALSE(harness->runtime_a->GetLinkSnapshot("").has_endpoint) << "nothing booked under no key";
}

// A failed burst with no PeerId given reads the peer from the last address it dialled: beside that peer's direct link
// it lands naming none.
TEST(AmpPunchCoordinatorTest, AFailedBurstWithNoPeerGivenReadsThePeerFromItsAddress) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  ASSERT_TRUE(LinkAToB(*harness));
  PunchBurstResult burst;
  burst.ok = false;
  burst.dialed = "/ip4/192.0.2.1/udp/1/adp/2/p2p/" + harness->peer_id_b;
  burst.error = "dial timed out";
  PublishIfPunchConnected(*harness->runtime_a, "", burst);
  EXPECT_TRUE(burst.ok) << "B's direct link stands";
  EXPECT_EQ(burst.dialed, "");
  EXPECT_EQ(burst.error, "");
  EXPECT_FALSE(harness->runtime_a->GetLinkSnapshot(harness->peer_id_b).has_endpoint) << "nothing booked for B";
}

// A failed burst for a known peer stays failed beside another peer's direct link, even when the last address it
// dialled names that other peer: the peer is the one given, not the one an address names.
TEST(AmpPunchCoordinatorTest, AFailedBurstForAKnownPeerStaysFailedBesideAnotherPeersLink) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  ASSERT_TRUE(LinkAToB(*harness));
  const std::string nobody = "/ip4/192.0.2.1/udp/1/adp/2/p2p/" + harness->peer_id_b;
  PunchBurstResult burst;
  burst.ok = false;
  burst.dialed = nobody;
  burst.error = "dial timed out";
  PublishIfPunchConnected(*harness->runtime_a, "12D3KooWSomeoneElse", burst);
  EXPECT_FALSE(burst.ok) << "B's link is not the known peer's";
  EXPECT_EQ(burst.dialed, nobody);
  EXPECT_EQ(burst.error, "dial timed out");
}

// A signaling burst at a peer already linked at none of the given addresses lands naming none, and its job puts the
// book back: A's book for B is as it was (docs/PEER_REACH.md § 4.2b).
TEST(AmpPunchCoordinatorTest, ASignalingBurstLandedElsewherePutsTheBookBack) {
  PunchExpiryStageFixture f;
  ASSERT_TRUE(PunchExpiryStageFixture::Create(&f));
  auto& harness = *f.harness;
  ASSERT_TRUE(static_cast<bool>(harness.runtime_a->RegisterEndpoint("b", harness.ma_b)));
  bool up = false;
  harness.runtime_a->EnsureAssociation("b", [&](pp::amp::LinkRoe r) { up = static_cast<bool>(r); });
  harness.PumpUntil([&] { return up; }, 2000);
  ASSERT_TRUE(up);
  AmpPunchCoordinator punch_a(*harness.runtime_a);
  punch_a.Start();
  const std::shared_ptr<JobBookings> a_bookings = JobBookings::Of(*harness.runtime_a);
  const std::optional<std::string> before = harness.runtime_a->PreferredMultiaddr(harness.peer_id_b);
  ASSERT_EQ(before, std::optional<std::string>(harness.ma_b)) << "B's PeerId reads the link's key";
  std::optional<AmpPunchCoordinator::PunchRoe> landed;
  punch_a.TrySignalingPunchBurstAsync(
      {f.blackhole_b}, [&](const AmpPunchCoordinator::PunchRoe& r) { landed = r; }, 500);
  harness.PumpUntil([&] { return landed.has_value(); }, 4000);
  ASSERT_TRUE(landed.has_value());
  ASSERT_TRUE(*landed) << landed->error().message;
  EXPECT_TRUE((*landed)->ok);
  EXPECT_EQ((*landed)->winner_multiaddr, "") << "none named";
  harness.PumpUntil([&] { return a_bookings->JobsOn(harness.peer_id_b) == 0; }, 200);
  EXPECT_EQ(a_bookings->JobsOn(harness.peer_id_b), 0U);
  EXPECT_EQ(harness.runtime_a->PreferredMultiaddr(harness.peer_id_b), before) << "the book as it was";
  punch_a.Stop();
}

} // namespace pp::mesh
