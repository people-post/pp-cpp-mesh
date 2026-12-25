#pragma once

#include "mesh/l4/circuit/CircuitHopAttemptBudget.h"

#include <cstddef>
#include <string>
#include <vector>

namespace pp::mesh {

/** Whether a missed bridge's relay is tried again in this reach, and whether that is told (H011). */
struct CircuitSameRelayRetry {
  bool retry = false;
  /** Announce the relay (on_relay_chosen), so the target re-parks there while the retry runs. */
  bool announce = false;
};

/**
 * After a bridge through `relay` missed with `code` (Generic when it acked with no session): one retry there, either
 * H013's (a relay the target advertised answered `not registered`, or timed out, which is how a late `not registered`
 * reads) or the sticky one's (H010, a fast fail at the sticky relay). A relay gets one retry per reach, whichever rule
 * gives it: `retried` holds the relays that had theirs, and a retry given is added to it. Only H013's retry after an
 * answered `not registered` is announced; after a timeout the relay may only hang.
 */
inline CircuitSameRelayRetry TakeSameRelayRetry(const CircuitTunnelErr code, const std::string& relay,
                                                const std::vector<std::string>& advertised, const std::string& sticky,
                                                const std::size_t bridges_started, std::vector<std::string>& retried) {
  const bool not_reg = code == CircuitTunnelErr::TargetNotReserved;
  const bool timed_out = code == CircuitTunnelErr::Timeout;
  const bool had_one = IsAdvertisedRelay(retried, relay); // a plain "is in the list"
  CircuitSameRelayRetry out;
  if (CircuitShouldRetrySameRelayOnNotReg(not_reg || timed_out, IsAdvertisedRelay(advertised, relay), had_one)) {
    out = {.retry = true, .announce = not_reg};
  } else if (CircuitShouldRetryStickyOnce(relay, sticky, had_one, CircuitBridgeMissIsFastFail(code), bridges_started)) {
    out = {.retry = true, .announce = false};
  }
  if (out.retry) {
    retried.push_back(relay);
  }
  return out;
}

} // namespace pp::mesh
