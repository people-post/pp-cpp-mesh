#pragma once

#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/link/AmpStack.h"
#include "amp/link/Types.h"
#include "common/Error.h"

#include <memory>
#include <string>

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

} // namespace pp::mesh::test
