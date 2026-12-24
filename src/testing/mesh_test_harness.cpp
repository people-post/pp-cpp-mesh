#include "mesh/testing/mesh_test_harness.h"

#include "crypto/Secret.h"

namespace pp::mesh::test {

pp::Roe<std::unique_ptr<AmpMeshHarness>> AmpMeshHarness::Create() {
  auto harness = std::make_unique<AmpMeshHarness>();
  harness->clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  harness->hub = pp::adp::MemoryDatagramIo::MakeHub();
  harness->addr_a = pp::adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
  harness->addr_b = pp::adp::IpEndpoint::V4(10, 0, 0, 2, 2000);
  harness->io_a = std::make_shared<pp::adp::MemoryDatagramIo>(harness->hub, harness->addr_a);
  harness->io_b = std::make_shared<pp::adp::MemoryDatagramIo>(harness->hub, harness->addr_b);

  auto alice_keys = crypto::MlDsa::GenerateKeyPair();
  auto bob_keys = crypto::MlDsa::GenerateKeyPair();
  if (!alice_keys || !bob_keys) {
    return pp::Error("amp mesh harness: keygen failed");
  }
  harness->alice.ml_dsa_secret_key = std::move(alice_keys->secret_key);
  harness->alice.ml_dsa_public_key = std::move(alice_keys->public_key);
  harness->bob.ml_dsa_secret_key = std::move(bob_keys->secret_key);
  harness->bob.ml_dsa_public_key = std::move(bob_keys->public_key);

  auto alice_id = DeriveTestPeerId(harness->alice.ml_dsa_public_key);
  auto bob_id = DeriveTestPeerId(harness->bob.ml_dsa_public_key);
  if (!alice_id || !bob_id) {
    return pp::Error("amp mesh harness: peer id derivation failed");
  }
  harness->peer_id_a = *alice_id;
  harness->peer_id_b = *bob_id;

  auto stack_a = MakeHarnessStack(harness->io_a, harness->clock, harness->alice, harness->peer_id_a);
  auto stack_b = MakeHarnessStack(harness->io_b, harness->clock, harness->bob, harness->peer_id_b);
  if (!stack_a || !stack_b) {
    return pp::Error("amp mesh harness: stack failed");
  }
  harness->stack_a = std::move(*stack_a);
  harness->stack_b = std::move(*stack_b);
  harness->runtime_a = &harness->stack_a->Runtime();
  harness->runtime_b = &harness->stack_b->Runtime();
  // Both accept, as every mesh host does (MeshHost): a seed's dial-back probe dials in from a node of its own.
  harness->runtime_a->SetAcceptInbound(true);
  harness->runtime_b->SetAcceptInbound(true);
  harness->runtime_a->Start();
  harness->runtime_b->Start();

  auto ma_b = pp::amp::FormatAdpMultiaddr(harness->addr_b, harness->peer_id_b);
  auto ma_a = pp::amp::FormatAdpMultiaddr(harness->addr_a, harness->peer_id_a);
  if (!ma_b || !ma_a) {
    return pp::Error("amp mesh harness: multiaddr format failed");
  }
  harness->ma_a = *ma_a;
  harness->ma_b = *ma_b;
  return harness;
}

void AmpMeshHarness::PumpBoth() {
  // Advance virtual time so ADP mint_id assoc ids stay unique across multiple Opens.
  clock->Advance(1);
  runtime_a->Pump();
  runtime_b->Pump();
  runtime_a->Tick();
  runtime_b->Tick();
}

void AmpMeshHarness::PumpUntil(const std::function<bool()>& done, const size_t max_rounds) {
  for (size_t i = 0; i < max_rounds && !done(); ++i) {
    PumpBoth();
  }
}

std::function<pp::Roe<std::unique_ptr<pp::amp::AmpStack>>()> AmpMeshHarness::ProbeNodesOnB() {
  auto next_port = std::make_shared<uint16_t>(uint16_t{40000});
  return [this, next_port]() -> pp::Roe<std::unique_ptr<pp::amp::AmpStack>> {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    if (!keys) {
      return keys.error();
    }
    auto made = pp::amp::MshIdentity::FromSecretKey(crypto::SecretBytes::Take(std::move(keys->secret_key)),
                                                    std::move(keys->public_key));
    if (!made) {
      return made.error();
    }
    pp::amp::MshIdentity identity = std::move(*made);
    auto id = DeriveTestPeerId(identity.ml_dsa_public_key);
    if (!id) {
      return id.error();
    }
    pp::adp::IpEndpoint at = addr_b;
    at.port = (*next_port)++;
    return MakeHarnessStack(std::make_shared<pp::adp::MemoryDatagramIo>(hub, at), clock, identity, *id);
  };
}

} // namespace pp::mesh::test
