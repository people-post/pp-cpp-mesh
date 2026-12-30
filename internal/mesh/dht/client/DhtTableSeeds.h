#pragma once

#include "mesh/dht/DhtRoutingTable.h"
#include "mesh/dht/client/DhtLookup.h"

#include <cstddef>
#include <functional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pp::mesh {

/** What a walk does with one of its table's entries when it seeds (docs/DHT.md § 4.4). */
enum class DhtTableSeat {
  /** Seeded, or kept in the reserve, at the contact's address (which the judge may have changed). */
  Ask,
  /** Passed over, and no near peer missing (one in soft reputation cooldown). */
  Skip,
  /** Passed over because the reach record holds it down: a near peer that gives the walk no answer. */
  HeldDown,
};

/** A walk's seeds from its table, and what it keeps beyond them. */
struct DhtTableSeeds {
  std::vector<DhtLookupCandidate> seeds;
  DhtLookupReserve reserve;
};

/**
 * Seeds a walk from its table's entries `closest` to the target, nearest first: the first `k` that `seat` says to
 * ask (one passed over leaves its place to the next), then up to `reserve_max` more as the reserve. An entry for one
 * of `query_peer_ids` (seeded already as a query peer) takes no place, among the seeds or in the reserve: it goes with
 * the seeds beside them, so the lookup keeps its address there as one to ask the query peer again at. The held-down
 * ones met before the last seed are the reserve's `passed_over`. `seat` may change a contact's address (a held-down
 * peer asked where a record names it).
 */
inline DhtTableSeeds DhtSeedFromTable(std::vector<DhtContact> closest,
                                      const std::unordered_set<std::string>& query_peer_ids, const size_t k,
                                      const size_t reserve_max, const std::function<DhtTableSeat(DhtContact&)>& seat) {
  DhtTableSeeds out;
  size_t seeded = 0; // table seeds that took a place
  for (DhtContact& contact : closest) {
    const bool seeding = seeded < k;
    if (!seeding && out.reserve.entries.size() >= reserve_max) {
      break;
    }
    const bool query_peer = query_peer_ids.contains(contact.peer_id);
    const DhtTableSeat verdict = seat(contact);
    if (verdict == DhtTableSeat::HeldDown && seeding && !query_peer) {
      ++out.reserve.passed_over;
    }
    if (verdict != DhtTableSeat::Ask) {
      continue;
    }
    DhtLookupCandidate candidate{std::move(contact.peer_id), contact.key, std::move(contact.multiaddr)};
    if (query_peer) {
      out.seeds.push_back(std::move(candidate)); // no place taken
    } else if (seeding) {
      out.seeds.push_back(std::move(candidate));
      ++seeded;
    } else {
      out.reserve.entries.push_back(std::move(candidate));
    }
  }
  return out;
}

} // namespace pp::mesh
