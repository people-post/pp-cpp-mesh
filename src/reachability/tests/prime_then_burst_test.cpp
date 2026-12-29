#include "mesh/reachability/punch/PunchBurst.h"

#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>

#include <chrono>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>

// A punch's burst (PrimeThenBurst): NAT primers at once, the burst after the hold, and the link it makes is punched
// (the mesh's lab, L2: two Linux NATs made a usable link 5 times in 10 without primers, 20 in 20 with them).

namespace pp::mesh {
namespace {

TEST(PrimeThenBurstTest, PrimersGoAtOnceAndTheBurstAfterTheHoldMakesAPunchedLink) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& h = **created;
  h.runtime_b->SetAcceptInbound(true);

  auto result = std::make_shared<std::optional<pp::amp::BurstDialResult>>();
  PrimeThenBurst(*h.runtime_a, {h.ma_b}, std::chrono::milliseconds(2000),
                 [result](pp::amp::BurstDialResult r) { *result = std::move(r); });
  ASSERT_EQ(h.io_a->Primed().size(), std::size(kPunchPrimerTtls)) << "a primer per TTL, at once";
  for (size_t i = 0; i < std::size(kPunchPrimerTtls); ++i) {
    EXPECT_EQ(h.io_a->Primed()[i].second, kPunchPrimerTtls[i]);
  }
  h.PumpBoth();
  EXPECT_EQ(h.runtime_a->CountLinks(), 0u) << "nothing dialed during the hold";

  for (int i = 0; i < 300 && !result->has_value(); ++i) {
    h.PumpBoth();
    h.clock->Advance(10);
  }
  ASSERT_TRUE(result->has_value());
  EXPECT_TRUE((*result)->ok) << (*result)->error;
  EXPECT_EQ(h.runtime_a->SnapshotByPeerId(h.peer_id_b).path_kind, pp::amp::LinkPathKind::Punched);
}

TEST(PrimeThenBurstTest, ABurstsWindowIsAtMostTenSeconds) {
  using std::chrono::milliseconds;
  EXPECT_EQ(PunchBurstWindow(milliseconds(0)), kPunchBurstDefaultWindow);
  EXPECT_EQ(PunchBurstWindow(milliseconds(-1)), kPunchBurstDefaultWindow);
  EXPECT_EQ(PunchBurstWindow(milliseconds::min()), kPunchBurstDefaultWindow);
  EXPECT_EQ(PunchBurstWindow(milliseconds(1)), milliseconds(1));
  EXPECT_EQ(PunchBurstWindow(milliseconds(2000)), milliseconds(2000));
  EXPECT_EQ(PunchBurstWindow(milliseconds(10'000)), milliseconds(10'000));
  EXPECT_EQ(PunchBurstWindow(milliseconds(10'001)), milliseconds(10'000));
  EXPECT_EQ(PunchBurstWindow(std::chrono::hours(1)), milliseconds(10'000));
  EXPECT_EQ(PunchBurstWindow(milliseconds::max()), milliseconds(10'000));
  EXPECT_EQ(kPunchBurstMostWindow.count(), static_cast<int64_t>(kPunchMaxWindowMs)) << "a message's cap is the same";
}

// A burst asked to run for an hour toward a peer that never answers gives up at 10 s (and the hold before it).
TEST(PrimeThenBurstTest, ABurstAskedForAnHourEndsAtTenSeconds) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& h = **created;
  const std::string nobody = "/ip4/192.0.2.1/udp/1/adp/2/p2p/" + h.peer_id_b; // TEST-NET-1: nothing answers
  auto result = std::make_shared<std::optional<pp::amp::BurstDialResult>>();
  const int64_t start = h.clock->NowMs();
  PrimeThenBurst(*h.runtime_a, {nobody}, std::chrono::hours(1),
                 [result](pp::amp::BurstDialResult r) { *result = std::move(r); });
  for (int i = 0; i < 2000 && !result->has_value(); ++i) {
    h.PumpBoth();
    h.clock->Advance(10);
  }
  ASSERT_TRUE(result->has_value()) << "still bursting after 20 s";
  EXPECT_FALSE((*result)->ok);
  const int64_t took = h.clock->NowMs() - start;
  EXPECT_GE(took, kPunchBurstMostWindow.count());
  EXPECT_LE(took, (kPunchBurstMostWindow + kPunchPrimerHold).count() + 100);
}

} // namespace
} // namespace pp::mesh
