#pragma once

#include "mesh/dht/DhtClocks.h"

#include "mesh/dht/DhtTypes.h"

#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace pp::mesh {

/**
 * The records their subjects STOREd here, and the host's own (docs/DHT.md § 8.6): what `find_peer` serves to anyone.
 * Thread-safe; the best seq wins per peer_id; full of live records, it refuses a new peer. Expiry is read on the wall
 * clock it is handed.
 */
class DhtRecordStore {
public:
  explicit DhtRecordStore(DhtClocks clocks = {}) : clocks_(std::move(clocks)) {}

  bool Put(PeerRoutingRecord record);
  std::optional<PeerRoutingRecord> Get(const std::string& peer_id) const;
  /** A live record is held for `peer_id`. */
  bool Contains(const std::string& peer_id) const;
  std::vector<PeerRoutingRecord> Snapshot() const;
  size_t Size() const;
  void Remove(const std::string& peer_id);

private:
  /** The record as received (its signed ttl_seconds is never rewritten) plus the store's own
   * clamped expiry, tracked separately so a re-verify of the stored record's signature still
   * matches what was signed. */
  struct StoredRecord {
    PeerRoutingRecord record;
    int64_t effective_expiry_seconds = 0;
  };

  void PruneExpiredLocked(int64_t now);

  DhtClocks clocks_;
  mutable std::mutex mutex_;
  std::unordered_map<std::string, StoredRecord> by_peer_id_;
};

/**
 * The records lookups found, each kept for whom it was found (docs/DHT.md § 8.6): `kSelf` for the host's own lookups,
 * else the PeerId of the asker a helped walk was for. Answered only to that one, never served to anyone else: what a
 * host holds at once then tells nobody about another's lookups. Thread-safe; the best seq wins per (for, peer_id);
 * full, it evicts the least recently used. Expiry as the store's.
 */
class DhtFoundRecords {
public:
  /** Whom a record was found for: the host itself. */
  static inline const std::string kSelf;
  static constexpr size_t kDefaultCapacity = 2048;

  explicit DhtFoundRecords(DhtClocks clocks = {}, size_t capacity = kDefaultCapacity)
      : clocks_(std::move(clocks)), capacity_(capacity > 0 ? capacity : 1) {}

  bool Put(const std::string& found_for, PeerRoutingRecord record);
  /**
   * A live record found for `found_for`; counts as a use (the last evicted). Every read is one: the host's own reads
   * of what it holds (DhtClient::Held) as well as answers.
   */
  std::optional<PeerRoutingRecord> Get(const std::string& found_for, const std::string& peer_id);
  /**
   * As Get, but only a record last found (Put, the same `seq` again too) at or after `since_ms` on the steady clock:
   * what a helper answers an asker from memory (docs/DHT.md § 8.2). An older one stays, for its TTL, as the `seq` a
   * new walk must beat.
   */
  std::optional<PeerRoutingRecord> GetFoundSince(const std::string& found_for, const std::string& peer_id,
                                                 int64_t since_ms);
  /** The live records found for `found_for`. */
  std::vector<PeerRoutingRecord> Snapshot(const std::string& found_for) const;
  /** The PeerIds of the live records found for `found_for`. */
  std::vector<std::string> PeerIds(const std::string& found_for) const;
  /** Live records, for whomever found. */
  size_t Size() const;

private:
  struct Entry {
    std::string found_for;
    PeerRoutingRecord record;
    int64_t effective_expiry_seconds = 0;
    /** Steady ms it was last Put. */
    int64_t found_ms = 0;
  };
  using Uses = std::list<Entry>; // most recently used first

  static std::string KeyOf(const std::string& found_for, const std::string& peer_id);
  void PruneExpiredLocked(int64_t now);

  DhtClocks clocks_;
  size_t capacity_;
  mutable std::mutex mutex_;
  Uses uses_;
  std::unordered_map<std::string, Uses::iterator> by_key_;
};

} // namespace pp::mesh
