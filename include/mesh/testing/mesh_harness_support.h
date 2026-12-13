#pragma once

#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/link/AmpStack.h"
#include "amp/link/Types.h"
#include "common/Error.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <utility>

namespace pp::mesh::test {

/** Deterministic test PeerIds for AMP harnesses (stub in lib/amp; L4 tests override in p2p/tests/support). */
pp::Roe<std::string> DeriveTestPeerId(const pp::amp::ByteVector& identity_public_key);

/** Wires `peer_id_from_identity` via `DeriveTestPeerId` for MemoryDatagramIo harnesses. */
pp::amp::PeerLinkConfig AmpMeshTestLinkConfig();

/**
 * One harness node on Amp's supported surface (v12): `AmpStack::Create` over `io` (a MemoryDatagramIo on the
 * harness's hub) and the harness's VirtualClock, with `identity` and `peer_id`, AmpMeshTestLinkConfig, not started.
 */
pp::Roe<std::unique_ptr<pp::amp::AmpStack>> MakeHarnessStack(std::shared_ptr<pp::adp::DatagramIo> io,
                                                             std::shared_ptr<pp::adp::Clock> clock,
                                                             const pp::amp::MshIdentity& identity,
                                                             const std::string& peer_id);

/**
 * A sync call on a manually driven harness (v12): the mesh's sync forms block their thread while the host's driver runs
 * the lane, so the call runs on a thread of its own while this one drives (`pump`) — the product's threading, the test
 * thread as the driver. Returns the call's answer.
 *
 * At most kWhilePumpingRoundsPerMs rounds per real millisecond: ahead of that, it waits for the answer instead. A
 * harness pump moves virtual time on, so a driver that spun freely ran it seconds ahead in the few milliseconds a loaded
 * machine left the call's thread unscheduled: idle links went dead by their liveness window under the test's feet
 * (punch tests failing about one full-suite run in 35). A budget, not a sleep per round: a sleep rounds up to the
 * system timer (about 15 ms on Windows), and the call's own real-time deadlines then end it first.
 */
inline constexpr int64_t kWhilePumpingRoundsPerMs = 5;

template <typename Call>
auto WhilePumping(Call&& call, const std::function<void()>& pump) -> decltype(call()) {
  using Steady = std::chrono::steady_clock;
  const auto start = Steady::now();
  int64_t rounds = 0;
  auto answer = std::async(std::launch::async, std::forward<Call>(call));
  while (answer.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
    const int64_t real_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Steady::now() - start).count();
    if (rounds >= (real_ms + 1) * kWhilePumpingRoundsPerMs) {
      (void)answer.wait_for(std::chrono::milliseconds(1)); // ahead of real time: the call's turn
      continue;
    }
    pump();
    ++rounds;
  }
  return answer.get();
}

} // namespace pp::mesh::test
