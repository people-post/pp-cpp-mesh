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
