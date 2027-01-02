#pragma once

#include "mesh/dht/DhtRecordStore.h"

#include <cstddef>

namespace pp::mesh {

/**
 * The records a host holds: those in `stored` and those in `found`, a PeerId found for the host and also stored
 * counting once, as the status's `records` lists it (DhtOpsStats::cached_records).
 */
size_t DhtRecordsHeld(const DhtRecordStore& stored, const DhtFoundRecords& found);

} // namespace pp::mesh
