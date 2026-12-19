#pragma once

#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "crypto/MlDsa.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/AmpStack.h"
#include "mesh/testing/mesh_harness_support.h"

#include <chrono>
#include <functional>
#include <memory>
#include <string>

namespace pp::mesh::test {

/**
 * Two-peer MemoryDatagramIo harness for AMP L4 protocol tests: two AmpStacks (Amp's supported node, v12) on one
 * hub and one VirtualClock, driven by hand. B takes inbound associations; A only dials until a test says otherwise
 * (`runtime_a->SetAcceptInbound(true)`).
 */
struct AmpMeshHarness {
  std::shared_ptr<pp::adp::VirtualClock> clock;
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub;
  std::shared_ptr<pp::adp::MemoryDatagramIo> io_a;
  std::shared_ptr<pp::adp::MemoryDatagramIo> io_b;
  pp::adp::IpEndpoint addr_a;
  pp::adp::IpEndpoint addr_b;
  pp::amp::MshIdentity alice;
  pp::amp::MshIdentity bob;
  /** The nodes (AmpStack::Create over io_x and clock). */
  std::unique_ptr<pp::amp::AmpStack> stack_a;
  std::unique_ptr<pp::amp::AmpStack> stack_b;
  /** The stacks' runtimes (the stacks own them). */
  pp::amp::AmpRuntime* runtime_a = nullptr;
  pp::amp::AmpRuntime* runtime_b = nullptr;
  std::string peer_id_a;
  std::string peer_id_b;
  std::string ma_a;
  std::string ma_b;

  /** AmpRuntime::PostToIo / PostAfter binders for L4 transport harnesses. */
  std::function<void(std::function<void()>)> MakePostIoA() {
    return [this](std::function<void()> task) {
      if (runtime_a && task) {
        runtime_a->PostToIo(std::move(task));
      }
    };
  }
  std::function<void(std::function<void()>)> MakePostIoB() {
    return [this](std::function<void()> task) {
      if (runtime_b && task) {
        runtime_b->PostToIo(std::move(task));
      }
    };
  }
  std::function<void(std::chrono::milliseconds, std::function<void()>)> MakePostAfterA() {
    return [this](std::chrono::milliseconds delay, std::function<void()> task) {
      if (runtime_a && task) {
        runtime_a->PostAfter(delay, std::move(task));
      }
    };
  }
  std::function<void(std::chrono::milliseconds, std::function<void()>)> MakePostAfterB() {
    return [this](std::chrono::milliseconds delay, std::function<void()> task) {
      if (runtime_b && task) {
        runtime_b->PostAfter(delay, std::move(task));
      }
    };
  }

  static pp::Roe<std::unique_ptr<AmpMeshHarness>> Create();

  /**
   * DialBackServer probe nodes for a seed on B (v14.4): B's address, a port of their own each (from 40000), a fresh
   * identity — another socket of the seed's host, as MakeOsDialBackProbeNode gives.
   */
  std::function<pp::Roe<std::unique_ptr<pp::amp::AmpStack>>()> ProbeNodesOnB();

  void PumpBoth();
  void PumpUntil(const std::function<bool()>& done, size_t max_rounds = 500);
};

} // namespace pp::mesh::test
