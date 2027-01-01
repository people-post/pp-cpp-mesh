#pragma once

#include "mesh/dht/DhtTypes.h"

#include <cstdint>
#include <limits>

namespace pp::mesh {

/** How far ahead of a reader's clock a record's `issued_at` or `seq` (ms) may be, and the record still be taken. */
inline constexpr int64_t kDhtRecordAheadSeconds = 5 * 60;

/**
 * `record` says a time more than kDhtRecordAheadSeconds ahead of `now_seconds`, the reader's clock: its `issued_at`,
 * or its `seq` read as the publisher's wall time in ms (docs/DHT.md § 4.5, § 4.5b). A writer's time is bounded by the
 * reader's clock plus the skew: a record past it is not taken, and one held that is now past it gives way to the
 * subject's next record. At a clock where the bound in ms does not fit the type (either end), no record is ahead.
 */
inline bool DhtRecordAhead(const PeerRoutingRecord& record, const int64_t now_seconds) {
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  constexpr int64_t kLeast = std::numeric_limits<int64_t>::min();
  if (now_seconds >= kMax / 1000 - kDhtRecordAheadSeconds || now_seconds < kLeast / 1000 - kDhtRecordAheadSeconds) {
    return false;
  }
  const int64_t bound_seconds = now_seconds + kDhtRecordAheadSeconds;
  return record.issued_at > bound_seconds || record.seq > bound_seconds * 1000 + 999;
}

} // namespace pp::mesh
