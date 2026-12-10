// The dial side of the rendezvous on a bench (mesh::test::ParkHarness): a caller's circuit reach bridges to a parked
// phone through relays that answer or never do, two at a time (docs/PEER_REACH.md § 5, Circuit dial).
#include "mesh/l4/circuit/CircuitHopAttemptBudget.h"
#include "mesh/host/MeshHostInternal.h"
#include "mesh/l4/circuit/serve/CircuitRelayServer.h"
#include "mesh/testing/park_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <optional>

namespace pp::mesh {
namespace {

using test::ParkHarness;
using RelayKind = ParkHarness::RelayKind;

std::unique_ptr<ParkHarness> MakeBench() {
  auto bench = ParkHarness::Create();
  EXPECT_TRUE(static_cast<bool>(bench)) << (bench ? "" : bench.error().message);
  if (!bench) {
    return nullptr;
  }
  auto caller = (*bench)->AddCaller();
  EXPECT_TRUE(static_cast<bool>(caller)) << (caller ? "" : caller.error().message);
  return caller ? std::move(*bench) : nullptr;
}

/** Parks the phone on `live` (the live relays), then runs one circuit from the caller; how long it took. */
struct CircuitRun {
  std::optional<CircuitReachRoe> result;
  int64_t took_ms = -1;
};

CircuitRun ParkThenReach(ParkHarness& bench, const std::vector<std::string>& live) {
  bench.Park().ReserveOnBootstrapSeeds();
  EXPECT_TRUE(bench.RunUntil(
      [&] {
        return std::all_of(live.begin(), live.end(), [&](const std::string& relay) { return bench.ParkedOn(relay); });
      },
      15'000))
      << "the phone did not park";
  CircuitRun run;
  const int64_t start = bench.ElapsedMs();
  auto done = [&run](CircuitReachRoe r) { run.result = r; };
  bench.CallerReach().TryEnsureCircuitOnlyAsync(bench.PhonePeerId(), done, {});
  bench.RunUntil([&] { return run.result.has_value(); }, 30'000);
  run.took_ms = bench.ElapsedMs() - start;
  return run;
}

size_t BridgesOn(ParkHarness& bench, const std::string& relay) {
  MeshHost* host = bench.RelayHost(relay);
  return host && MeshHostInternal::AmpCircuitServer(*host)
             ? MeshHostInternal::AmpCircuitServer(*host)->RuntimeStats().active_bridges
             : 0;
}

size_t PendingOn(ParkHarness& bench, const std::string& relay) {
  MeshHost* host = bench.RelayHost(relay);
  return host && MeshHostInternal::AmpCircuitServer(*host)
             ? MeshHostInternal::AmpCircuitServer(*host)->RuntimeStats().pending_tunnels
             : 0;
}

// The first relay tried never answered, and the circuit waited its whole bridge timeout (4 s)
// before trying the second. Bridged to together, the second's answer is the circuit's.
TEST(CircuitWalkTest, ASilentFirstRelayCostsNoBridgeTimeout) {
  auto bench = MakeBench();
  ASSERT_NE(bench, nullptr);
  auto silent = bench->AddRelay(RelayKind::Unreachable);
  auto live = bench->AddRelay(RelayKind::Answers);
  ASSERT_TRUE(silent && live);

  const CircuitRun run = ParkThenReach(*bench, {*live});
  ASSERT_TRUE(run.result.has_value()) << "no answer";
  ASSERT_TRUE(*run.result) << run.result->error().message;
  EXPECT_LT(run.took_ms, 2000) << "the silent relay held the circuit up";
  EXPECT_EQ(bench->CallerReach().LastGoodRelayPeerKey(), *live);
  EXPECT_TRUE(MeshHostInternal::ChatDeps(bench->Caller())->links.IsConnected(bench->PhonePeerId()));
}

// Two relays that both answer: one circuit, through the first to ack; the other bridge is cancelled, and nothing
// of it stays at its relay or at the caller.
TEST(CircuitWalkTest, TwoLiveRelaysMakeOneCircuitAndTheOtherIsCancelled) {
  auto bench = MakeBench();
  ASSERT_NE(bench, nullptr);
  auto first = bench->AddRelay(RelayKind::Answers);
  auto second = bench->AddRelay(RelayKind::Answers);
  ASSERT_TRUE(first && second);

  const CircuitRun run = ParkThenReach(*bench, {*first, *second});
  ASSERT_TRUE(run.result.has_value()) << "no answer";
  ASSERT_TRUE(*run.result) << run.result->error().message;
  bench->RunUntil([] { return false; }, 3000); // the loser's teardown crosses the hub
  const std::string winner = bench->CallerReach().LastGoodRelayPeerKey();
  ASSERT_TRUE(winner == *first || winner == *second) << winner;
  const std::string loser = winner == *first ? *second : *first;
  EXPECT_EQ(BridgesOn(*bench, winner), 3u) << "the circuit and its tier-1 and tier-3 carriers";
  EXPECT_EQ(BridgesOn(*bench, loser), 0u) << "the cancelled bridge still spliced at its relay";
  EXPECT_EQ(PendingOn(*bench, loser), 0u);
  EXPECT_EQ(MeshHostInternal::AmpCircuitClient(bench->Caller())->TunnelCount(), 1u)
      << "the caller holds the winner only";
  EXPECT_TRUE(MeshHostInternal::ChatDeps(bench->Caller())->links.IsConnected(bench->PhonePeerId()));
}

// Carriers per tier (pp-specs traffic-classes TC008): over a relay that forwards by tier, the nested link adds a
// tier-1 and a tier-3 carrier, each a bridge of its own, and they join — a carrier that never joined would be closed
// after its last Join (about 6 s) — so the relay forwards each tier as such. The caller keeps no record of them: the
// link owns them.
TEST(CircuitWalkTest, ACircuitCarriesTiersOneAndThreeOnBridgesOfTheirOwn) {
  auto bench = MakeBench();
  ASSERT_NE(bench, nullptr);
  auto relay = bench->AddRelay(RelayKind::Answers);
  ASSERT_TRUE(relay);

  const CircuitRun run = ParkThenReach(*bench, {*relay});
  ASSERT_TRUE(run.result.has_value()) << "no answer";
  ASSERT_TRUE(*run.result) << run.result->error().message;
  bench->RunUntil([&] { return BridgesOn(*bench, *relay) == 3u; }, 3000);
  EXPECT_EQ(BridgesOn(*bench, *relay), 3u);
  // Kept in use, as a call keeps it (an idle circuit is let go in a few seconds), past the Joins' give-up.
  MeshHostInternal::ChatDeps(bench->Caller())->links.MarkWarm(bench->PhonePeerId());
  bench->RunUntil([] { return false; }, 10'000);
  EXPECT_EQ(BridgesOn(*bench, *relay), 3u) << "the tier carriers joined and stay";
  EXPECT_EQ(MeshHostInternal::AmpCircuitClient(bench->Caller())->TunnelCount(), 1u) << "their records went";
  EXPECT_TRUE(MeshHostInternal::ChatDeps(bench->Caller())->links.IsConnected(bench->PhonePeerId()));
}

// Both relays bridged to first never answer: the walk goes on down the list, as one at a time did — the pair cost
// one bridge timeout, not two.
TEST(CircuitWalkTest, TwoSilentRelaysFallThroughToTheNext) {
  auto bench = MakeBench();
  ASSERT_NE(bench, nullptr);
  auto silent_a = bench->AddRelay(RelayKind::Unreachable);
  auto silent_b = bench->AddRelay(RelayKind::Unreachable);
  auto live = bench->AddRelay(RelayKind::Answers);
  ASSERT_TRUE(silent_a && silent_b && live);

  const CircuitRun run = ParkThenReach(*bench, {*live});
  ASSERT_TRUE(run.result.has_value()) << "no answer";
  ASSERT_TRUE(*run.result) << run.result->error().message;
  EXPECT_GE(run.took_ms, 4000) << "the silent pair's bridge timeout first";
  EXPECT_LT(run.took_ms, 7000);
  EXPECT_EQ(bench->CallerReach().LastGoodRelayPeerKey(), *live);
}

// No relay answers: the walk gives up within its envelope, having spent its bridges, and holds nothing.
TEST(CircuitWalkTest, NoRelayAnswersAndTheWalkEndsInItsEnvelope) {
  auto bench = MakeBench();
  ASSERT_NE(bench, nullptr);
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(bench->AddRelay(RelayKind::Unreachable));
  }
  const CircuitRun run = ParkThenReach(*bench, {});
  ASSERT_TRUE(run.result.has_value()) << "no answer";
  EXPECT_FALSE(*run.result);
  EXPECT_LE(run.took_ms, kCircuitReachEnvelopeMs + 1000);
  bench->RunUntil([] { return false; }, 1000);
  EXPECT_EQ(MeshHostInternal::AmpCircuitClient(bench->Caller())->TunnelCount(), 0u);
}

} // namespace
} // namespace pp::mesh
