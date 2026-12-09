#pragma once

#include "amp/link/MeshRuntime.h"

#include <chrono>
#include <string>
#include <vector>

namespace pp::mesh {

/** Adapter from MeshRuntime::BurstDialResult for ACP result publish. */
struct PunchBurstResult {
  bool ok = false;
  std::string dialed;
  std::string error;
};

/** True when Connected ADP exists for peer_id (not carrier). */
bool PeerAlreadyConnectedDirect(const pp::amp::MeshRuntime& runtime, const std::string& peer_id);

/**
 * NAT primers before a punch's burst (the mesh's lab, L2): TTL 2 passes a home NAT, 3 a carrier NAT behind it; both die
 * before a peer's NAT more hops away. The hold gives the peer time to prime its own NAT before our burst reaches it:
 * the two sides hear of the punch at different moments, and a NAT that sees the peer's first datagram before its own
 * side has sent gives that side another port (the punch then aims at a port nobody listens on).
 */
inline constexpr int kPunchPrimerTtls[] = {2, 3};
inline constexpr std::chrono::milliseconds kPunchPrimerHold{300};

/**
 * A punch's burst through Amp's BurstDial with NAT primers (kPunchPrimerTtls, at once) and kPunchPrimerHold before the
 * burst; a link to the peer that lands meanwhile counts as punched (Amp v7.3). `on_done` as BurstDial's. On the io lane.
 */
void PrimeThenBurst(pp::amp::MeshRuntime& runtime, std::vector<std::string> multiaddrs,
                    std::chrono::milliseconds window, pp::amp::MeshRuntime::BurstDialCb on_done);

} // namespace pp::mesh
