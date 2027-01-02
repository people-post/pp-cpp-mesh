#pragma once

#include "mesh/dht/DhtRecordStore.h"

#include <cstddef>

namespace pp::mesh {

/** DhtOpsStats's two counts of records, from one reading of the store and the found part. */
struct DhtHeldCounts {
  /** The records held: the store's and the found ones, a PeerId found for the host and also stored counting once. */
  size_t held = 0;
  /** The records found, for whomever. `held` is never below it. */
  size_t found = 0;
};

/** The records a host holds in `stored` and `found`, as the status's `records` lists them (DhtOpsStats). */
DhtHeldCounts DhtRecordsHeld(const DhtRecordStore& stored, const DhtFoundRecords& found);

} // namespace pp::mesh
