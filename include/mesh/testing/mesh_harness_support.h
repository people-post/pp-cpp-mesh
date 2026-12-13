#pragma once

#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/link/AmpStack.h"
#include "amp/link/Types.h"
#include "common/Error.h"

#include <chrono>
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
 * Each round waits up to kWhilePumpingPace for the answer before it pumps. A harness pump moves virtual time on, so a
 * driver that spun with no wait ran it seconds ahead in the few milliseconds a loaded machine left the call's thread
 * unscheduled: idle links went dead by their liveness window under the test's feet (punch tests failing about one
 * full-suite run in 35). Paced, virtual time runs at most about five times real time.
 */
inline constexpr std::chrono::microseconds kWhilePumpingPace{200};

template <typename Call>
auto WhilePumping(Call&& call, const std::function<void()>& pump) -> decltype(call()) {
  auto answer = std::async(std::launch::async, std::forward<Call>(call));
  while (answer.wait_for(kWhilePumpingPace) != std::future_status::ready) {
    pump();
  }
  return answer.get();
}

} // namespace pp::mesh::test
