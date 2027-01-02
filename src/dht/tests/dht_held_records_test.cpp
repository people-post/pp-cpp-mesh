// The count of records a host holds (DhtOpsStats::cached_records): the store's and the found ones, a PeerId in both
// once. The parts are read under locks of their own, so a part can change between two of the count's reads.

#include "mesh/dht/DhtHeldRecords.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>

namespace pp::mesh {
namespace {

constexpr int64_t kStartMs = int64_t{1'800'000'000} * 1000;

PeerRoutingRecord Record(const std::string& peer_id, const int64_t seq, const int64_t ttl_seconds,
                         const int64_t now_ms) {
  PeerRoutingRecord record;
  record.peer_id = peer_id;
  record.seq = seq;
  record.ttl_seconds = ttl_seconds;
  record.issued_at = now_ms / 1000;
  record.multiaddrs = {"/ip4/203.0.113.7/udp/443/adp/2/p2p/" + peer_id};
  return record;
}

// One PeerId in both parts, and one in each alone: 3 records held.
TEST(DhtHeldRecordsTest, APeerIdHeldInBothPartsCountsOnce) {
  constexpr int64_t now_ms = kStartMs;
  const DhtClocks clocks{.wall_ms = [] { return now_ms; }};
  DhtRecordStore stored(clocks);
  DhtFoundRecords found(clocks);
  ASSERT_TRUE(stored.Put(Record("12D3KooWBoth", 1, 3600, now_ms)));
  ASSERT_TRUE(found.Put(DhtFoundRecords::kSelf, Record("12D3KooWBoth", 2, 3600, now_ms)));
  ASSERT_TRUE(stored.Put(Record("12D3KooWStored", 1, 3600, now_ms)));
  ASSERT_TRUE(found.Put(DhtFoundRecords::kSelf, Record("12D3KooWFound", 1, 3600, now_ms)));
  const DhtHeldCounts counts = DhtRecordsHeld(stored, found);
  EXPECT_EQ(counts.held, 3U);
  EXPECT_EQ(counts.found, 2U);
}

// The stored copy of a PeerId expires while the count reads the store (its clock moves past the copy's lifetime
// between two reads); the found copy lives on. The host holds one record for it, before and after.
TEST(DhtHeldRecordsTest, AStoredCopyThatExpiresAsTheStoreIsReadLeavesTheFoundOneCounted) {
  int64_t store_ms = kStartMs;
  bool step = false;
  DhtRecordStore stored(DhtClocks{.wall_ms = [&store_ms, &step] {
    const int64_t now = store_ms;
    if (step) {
      store_ms += 61'000; // past the stored copy's 60 s
    }
    return now;
  }});
  const DhtClocks found_clock{.wall_ms = [] { return kStartMs; }};
  DhtFoundRecords found(found_clock);
  ASSERT_TRUE(stored.Put(Record("12D3KooWBoth", 1, 60, kStartMs)));
  ASSERT_TRUE(found.Put(DhtFoundRecords::kSelf, Record("12D3KooWBoth", 2, 3600, kStartMs)));
  step = true;
  const DhtHeldCounts counts = DhtRecordsHeld(stored, found);
  EXPECT_EQ(counts.held, 1U);
  EXPECT_EQ(counts.found, 1U);
}

// A lookup's record for the host lands while the count reads the found part (between two of its reads), and the stored
// copy of the same PeerId expires as the store is read: the count is at most what the host holds, never a wrap.
TEST(DhtHeldRecordsTest, ARecordFoundAsTheCountReadsNeverMakesItWrap) {
  int64_t store_ms = kStartMs;
  bool step = false;
  DhtRecordStore stored(DhtClocks{.wall_ms = [&store_ms, &step] {
    const int64_t now = store_ms;
    if (step) {
      store_ms += 61'000;
    }
    return now;
  }});
  DhtFoundRecords* found_ptr = nullptr;
  int found_reads = 0;
  bool land = false;
  DhtFoundRecords found(DhtClocks{.wall_ms = [&found_ptr, &found_reads, &land] {
    if (land && ++found_reads == 2) { // the found part's second read: a lookup's answer lands first
      land = false;
      (void)found_ptr->Put(DhtFoundRecords::kSelf, Record("12D3KooWBoth", 2, 3600, kStartMs));
    }
    return kStartMs;
  }});
  found_ptr = &found;
  ASSERT_TRUE(stored.Put(Record("12D3KooWBoth", 1, 60, kStartMs)));
  step = true;
  land = true;
  const DhtHeldCounts counts = DhtRecordsHeld(stored, found);
  EXPECT_LE(counts.held, 1U);
  EXPECT_GE(counts.held, counts.found);
}

} // namespace
} // namespace pp::mesh
