#pragma once

#include "mesh/reachability/punch/PunchBurst.h"
#include "mesh/shared/JobBookings.h"

#include <memory>

namespace pp::mesh {

/**
 * A punch job's end, after its burst (PublishIfPunchConnected ran on it): what the job booked is kept only when the
 * burst names a winner, the given address the peer's direct link stands at; otherwise the book goes back
 * (docs/PEER_REACH.md § 4.2b). Nothing when the job booked nothing.
 */
inline void EndPunchJob(const std::shared_ptr<JobBookings::Booking>& booked, const PunchBurstResult& burst) {
  if (booked) {
    booked->End(/*keep=*/burst.ok && !burst.dialed.empty());
  }
}

} // namespace pp::mesh
