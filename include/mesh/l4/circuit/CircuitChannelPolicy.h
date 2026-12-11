#pragma once

#include "amp/L3/ChannelPolicy.h"
#include "amp/link/Types.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"

#include "amp/L3/TrafficClass.h"

#include <cstdint>
#include <optional>
#include <string>

namespace pp::mesh {

/** Channel policy for a circuit leg carrying `target_protocol` (both ends of a tunnel agree on it). */
inline pp::amp::ChannelPolicy CircuitTargetChannelPolicy(const std::string& target_protocol) {
  if (target_protocol == pp::amp::kAmpCircuitCarrierProtocolId) {
    return pp::amp::CircuitCarrierChannelPolicy();
  }
  return pp::amp::CircuitTunnelChannelPolicy();
}

/**
 * A circuit request's channel while its answer is pending. The relay may hold a bridge for its far-leg wait
 * (kCircuitServeDialFarLegWaitMs) or a dial's handshake, longer than a cold link's liveness window (Amp's 5 s), and
 * nothing crosses the link meanwhile: a cold link to the relay went before the answer (a coded refusal) could. Each end
 * holds the link warm while the request waits and lowers it once answered (ChannelSession::SetKeepaliveTier), each on
 * its own, so the link stays up when the other end is on an older release.
 */
inline pp::amp::ChannelPolicy CircuitPendingRequestPolicy(pp::amp::ChannelPolicy policy) {
  policy.keepalive = pp::amp::KeepaliveTier::Warm;
  return policy;
}

/**
 * The class a relay forwards a nested link's carrier in, by the tier the dialer named (pp-specs traffic-classes TC008):
 * tier 1 first and never dropped at a deadline (its control rides a lane), tier 3 last; nullopt (the first carrier, or
 * no tier) leaves the carrier's own (tier 2).
 */
inline std::optional<pp::amp::TrafficClass> CircuitCarrierTierClass(const int64_t tier) {
  if (tier == 1) {
    return pp::amp::TrafficClass::Control;
  }
  if (tier == 3) {
    return pp::amp::TrafficClass::Background;
  }
  return std::nullopt;
}

} // namespace pp::mesh
