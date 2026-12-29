#pragma once

#include "amp/link/AmpRuntime.h"
#include "mesh/reachability/punch/PunchLogic.h"

#include <chrono>
#include <string>
#include <vector>

namespace pp::mesh {

/** Adapter from AmpRuntime::BurstDialResult for ACP result publish. */
struct PunchBurstResult {
  bool ok = false;
  std::string dialed;
  std::string error;
};

/** True when Connected ADP exists for peer_id (not carrier). */
bool PeerAlreadyConnectedDirect(const pp::amp::AmpRuntime& runtime, const std::string& peer_id);

/**
 * NAT primers before a punch's burst (the mesh's lab, L2): TTL 2 passes a home NAT, 3 a carrier NAT behind it; both die
 * before a peer's NAT more hops away. The hold gives the peer time to prime its own NAT before our burst reaches it:
 * the two sides hear of the punch at different moments, and a NAT that sees the peer's first datagram before its own
 * side has sent gives that side another port (the punch then aims at a port nobody listens on).
 */
inline constexpr int kPunchPrimerTtls[] = {2, 3};
inline constexpr std::chrono::milliseconds kPunchPrimerHold{300};

/** The window a burst runs for when none is named, and the longest it runs for whatever is named (a message's too). */
inline constexpr std::chrono::milliseconds kPunchBurstDefaultWindow{2000};
inline constexpr std::chrono::milliseconds kPunchBurstMostWindow{kPunchMaxWindowMs};

/** The window a burst asked to run for `asked` runs for: kPunchBurstDefaultWindow when 0 or less, else at most 10 s. */
std::chrono::milliseconds PunchBurstWindow(std::chrono::milliseconds asked);

/**
 * A punch's burst through Amp's BurstDial with NAT primers (kPunchPrimerTtls, at once) and kPunchPrimerHold before the
 * burst; a link to the peer that lands meanwhile counts as punched (Amp v7.3). It runs for PunchBurstWindow(`window`),
 * whoever named the window. `on_done` as BurstDial's. On the io lane.
 */
void PrimeThenBurst(pp::amp::AmpRuntime& runtime, std::vector<std::string> multiaddrs, std::chrono::milliseconds window,
                    pp::amp::AmpRuntime::BurstDialCb on_done);

} // namespace pp::mesh
