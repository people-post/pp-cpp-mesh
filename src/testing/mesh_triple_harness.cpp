#include "mesh/testing/mesh_triple_harness.h"

namespace pp::mesh::test {

pp::Roe<std::unique_ptr<AmpMeshTripleHarness>> AmpMeshTripleHarness::Create(
    const std::function<void(pp::amp::PeerLinkConfig&)>& tune_b) {
  auto harness = std::make_unique<AmpMeshTripleHarness>();
  harness->clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  harness->hub = pp::adp::MemoryDatagramIo::MakeHub();
  harness->addr_a = pp::adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
  harness->addr_r = pp::adp::IpEndpoint::V4(10, 0, 0, 3, 3000);
  harness->addr_b = pp::adp::IpEndpoint::V4(10, 0, 0, 2, 2000);
  harness->io_a = std::make_shared<pp::adp::MemoryDatagramIo>(harness->hub, harness->addr_a);
  harness->io_r = std::make_shared<pp::adp::MemoryDatagramIo>(harness->hub, harness->addr_r);
  harness->io_b = std::make_shared<pp::adp::MemoryDatagramIo>(harness->hub, harness->addr_b);

  auto alice_keys = crypto::MlDsa::GenerateKeyPair();
  auto relay_keys = crypto::MlDsa::GenerateKeyPair();
  auto bob_keys = crypto::MlDsa::GenerateKeyPair();
  if (!alice_keys || !relay_keys || !bob_keys) {
    return pp::Error("amp triple harness: keygen failed");
  }
  harness->alice.ml_dsa_secret_key = std::move(alice_keys->secret_key);
  harness->alice.ml_dsa_public_key = std::move(alice_keys->public_key);
  harness->relay.ml_dsa_secret_key = std::move(relay_keys->secret_key);
  harness->relay.ml_dsa_public_key = std::move(relay_keys->public_key);
  harness->bob.ml_dsa_secret_key = std::move(bob_keys->secret_key);
  harness->bob.ml_dsa_public_key = std::move(bob_keys->public_key);

  auto alice_id = DeriveTestPeerId(harness->alice.ml_dsa_public_key);
  auto relay_id = DeriveTestPeerId(harness->relay.ml_dsa_public_key);
  auto bob_id = DeriveTestPeerId(harness->bob.ml_dsa_public_key);
  if (!alice_id || !relay_id || !bob_id) {
    return pp::Error("amp triple harness: peer id derivation failed");
  }
  harness->peer_id_a = *alice_id;
  harness->peer_id_r = *relay_id;
  harness->peer_id_b = *bob_id;

  auto stack_a = MakeHarnessStack(harness->io_a, harness->clock, harness->alice, harness->peer_id_a);
  auto stack_r = MakeHarnessStack(harness->io_r, harness->clock, harness->relay, harness->peer_id_r);
  auto stack_b = MakeHarnessStack(harness->io_b, harness->clock, harness->bob, harness->peer_id_b, tune_b);
  if (!stack_a || !stack_r || !stack_b) {
    return pp::Error("amp triple harness: stack failed");
  }
  harness->stack_a = std::move(*stack_a);
  harness->stack_r = std::move(*stack_r);
  harness->stack_b = std::move(*stack_b);
  harness->runtime_a = &harness->stack_a->Runtime();
  harness->runtime_r = &harness->stack_r->Runtime();
  harness->runtime_b = &harness->stack_b->Runtime();
  harness->runtime_r->SetAcceptInbound(true);
  harness->runtime_b->SetAcceptInbound(true);
  harness->runtime_a->Start();
  harness->runtime_r->Start();
  harness->runtime_b->Start();

  auto ma_a = pp::amp::FormatAdpMultiaddr(harness->addr_a, harness->peer_id_a);
  auto ma_r = pp::amp::FormatAdpMultiaddr(harness->addr_r, harness->peer_id_r);
  auto ma_b = pp::amp::FormatAdpMultiaddr(harness->addr_b, harness->peer_id_b);
  if (!ma_a || !ma_r || !ma_b) {
    return pp::Error("amp triple harness: multiaddr format failed");
  }
  harness->ma_a = *ma_a;
  harness->ma_r = *ma_r;
  harness->ma_b = *ma_b;
  return harness;
}

void AmpMeshTripleHarness::PumpAll() {
  // Advance virtual time so ADP Connection::Open mint_id values stay unique when a
  // peer opens a second association (e.g. introducer Session then punch burst).
  clock->Advance(1);
  runtime_a->Pump();
  runtime_r->Pump();
  runtime_b->Pump();
  runtime_a->Tick();
  runtime_r->Tick();
  runtime_b->Tick();
}

void AmpMeshTripleHarness::PumpUntil(const std::function<bool()>& done, const size_t max_rounds) {
  for (size_t i = 0; i < max_rounds && !done(); ++i) {
    PumpAll();
  }
}

} // namespace pp::mesh::test
