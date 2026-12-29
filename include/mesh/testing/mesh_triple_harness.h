#pragma once

#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "crypto/MlDsa.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/AmpStack.h"
#include "mesh/testing/mesh_harness_support.h"

#include <functional>
#include <memory>
#include <string>

namespace pp::mesh::test {

/**
 * Three-peer MemoryDatagramIo harness (client A, relay R, target B) for AMP circuit tests: three AmpStacks (Amp's
 * supported node, v12) on one hub and one VirtualClock, driven by hand. R and B take inbound associations.
 */
struct AmpMeshTripleHarness {
  std::shared_ptr<pp::adp::VirtualClock> clock;
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub;
  std::shared_ptr<pp::adp::MemoryDatagramIo> io_a;
  std::shared_ptr<pp::adp::MemoryDatagramIo> io_r;
  std::shared_ptr<pp::adp::MemoryDatagramIo> io_b;
  pp::adp::IpEndpoint addr_a;
  pp::adp::IpEndpoint addr_r;
  pp::adp::IpEndpoint addr_b;
  pp::amp::MshIdentity alice;
  pp::amp::MshIdentity relay;
  pp::amp::MshIdentity bob;
  /** The nodes (AmpStack::Create over io_x and clock). */
  std::unique_ptr<pp::amp::AmpStack> stack_a;
  std::unique_ptr<pp::amp::AmpStack> stack_r;
  std::unique_ptr<pp::amp::AmpStack> stack_b;
  /** The stacks' runtimes (the stacks own them). */
  pp::amp::AmpRuntime* runtime_a = nullptr;
  pp::amp::AmpRuntime* runtime_r = nullptr;
  pp::amp::AmpRuntime* runtime_b = nullptr;
  std::string peer_id_a;
  std::string peer_id_r;
  std::string peer_id_b;
  std::string ma_a;
  std::string ma_r;
  std::string ma_b;

  /** `tune_b`: changes B's link config (its caps, say) before its node is made. */
  static pp::Roe<std::unique_ptr<AmpMeshTripleHarness>> Create(
      const std::function<void(pp::amp::PeerLinkConfig&)>& tune_b = {});

  void PumpAll();
  void PumpUntil(const std::function<bool()>& done, size_t max_rounds = 800);
};

} // namespace pp::mesh::test
