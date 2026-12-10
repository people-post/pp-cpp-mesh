#include "mesh/reachability/punch/PunchBurst.h"

#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>

#include <chrono>
#include <iterator>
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

} // namespace
} // namespace pp::mesh
