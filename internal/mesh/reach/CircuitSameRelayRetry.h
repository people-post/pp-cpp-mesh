#pragma once

#include "mesh/l4/circuit/CircuitHopAttemptBudget.h"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {

/** Whether a missed bridge's relay is tried again in this reach, when, and whether that is told (H011). */
struct CircuitSameRelayRetry {
  bool retry = false;
  /** Announce the relay (on_relay_chosen), so the target re-parks there while the retry runs. */
  bool announce = false;
  /** The retry waits behind every relay not yet tried (TakeNextCircuitRelay's `later`); else it goes first. */
  bool later = false;
};

/**
 * After a bridge through `relay` missed with `code` (Generic when it acked with no session): one retry there, or none.
 * - `not registered` at a relay the target advertised (H013): its reservation there may be renewing. Retried first,
 *   and announced.
 * - A fast fail at the sticky relay (H010): retried first, unannounced.
 * - A timeout at a relay the target advertised, which is how a `not registered` that came back late reads: retried
 *   once the relays not yet tried are spent, unannounced — the relay may only hang.
 * A relay gets one retry per reach, whichever rule gives it: `retried` holds the relays that had theirs, and a retry
 * given is added to it.
 */
inline CircuitSameRelayRetry TakeSameRelayRetry(const CircuitTunnelErr code, const std::string& relay,
                                                const std::vector<std::string>& advertised, const std::string& sticky,
                                                const std::size_t bridges_started, std::vector<std::string>& retried) {
  const bool had_one = IsAdvertisedRelay(retried, relay); // a plain "is in the list"
  const bool is_advertised = IsAdvertisedRelay(advertised, relay);
  CircuitSameRelayRetry out;
  if (CircuitShouldRetrySameRelayOnNotReg(code == CircuitTunnelErr::TargetNotReserved, is_advertised, had_one)) {
    out = {.retry = true, .announce = true, .later = false};
  } else if (CircuitShouldRetryStickyOnce(relay, sticky, had_one, CircuitBridgeMissIsFastFail(code), bridges_started)) {
    out = {.retry = true, .announce = false, .later = false};
  } else if (CircuitShouldRetrySameRelayOnNotReg(code == CircuitTunnelErr::Timeout, is_advertised, had_one)) {
    out = {.retry = true, .announce = false, .later = true};
  }
  if (out.retry) {
    retried.push_back(relay);
  }
  return out;
}

/** The walk's next bridge: a relay, and whether it is one not tried yet in this reach (`relays`). */
struct CircuitNextRelay {
  std::string relay;
  bool untried = false;
};

/**
 * The relay the walk bridges next, taken off its list: a retry that goes first (`again`), else the next relay not yet
 * tried (`relays` from `next`, which moves on), else a retry that waits behind them (`later`). None when all are
 * spent. The bridge cap and the envelope are the caller's.
 */
inline std::optional<CircuitNextRelay> TakeNextCircuitRelay(std::vector<std::string>& again,
                                                            const std::vector<std::string>& relays, std::size_t& next,
                                                            std::vector<std::string>& later) {
  if (!again.empty()) {
    CircuitNextRelay out{.relay = again.front(), .untried = false};
    again.erase(again.begin());
    return out;
  }
  if (next < relays.size()) {
    return CircuitNextRelay{.relay = relays[next++], .untried = true};
  }
  if (!later.empty()) {
    CircuitNextRelay out{.relay = later.front(), .untried = false};
    later.erase(later.begin());
    return out;
  }
  return std::nullopt;
}

} // namespace pp::mesh
