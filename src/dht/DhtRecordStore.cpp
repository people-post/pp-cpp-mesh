#include "mesh/dht/DhtRecordStore.h"

#include "mesh/dht/DhtHeldRecords.h"
#include "mesh/dht/DhtRecordAhead.h"
#include "mesh/dht/DhtRecordCodec.h"

#include <limits>
#include <unordered_set>

namespace pp::mesh {

namespace {
/** Peer-controlled ttl (see AmpDhtProtocol inbound "store") — cap so a record can't outlive this. */
constexpr int64_t kMaxRecordTtlSeconds = 24 * 3600;
/** Bound total memory: one entry per distinct peer_id (unbounded otherwise — a DoS vector). */
constexpr size_t kMaxRecords = 4096;

/**
 * When a record taken at `now_seconds` stops being held: min(issued_at, now) + min(ttl_seconds,
 * kMaxRecordTtlSeconds), without touching the record itself. Counted from when the holder took it at the latest, so a
 * record is held at most its capped ttl from then, whatever `issued_at` it states.
 */
int64_t EffectiveExpirySeconds(const PeerRoutingRecord& record, const int64_t now_seconds) {
  const int64_t capped_ttl = std::min(record.ttl_seconds, kMaxRecordTtlSeconds);
  const int64_t from = std::min(record.issued_at, now_seconds);
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  if (from > kMax - capped_ttl) {
    return kMax;
  }
  return from + capped_ttl;
}

bool StoredExpired(const int64_t effective_expiry_seconds, const int64_t now_seconds) {
  return now_seconds > effective_expiry_seconds;
}
} // namespace

bool DhtRecordStore::Put(PeerRoutingRecord record) {
  if (record.peer_id.empty()) {
    return false;
  }
  const int64_t now = clocks_.WallSeconds();
  if (PeerRoutingRecordExpired(record, now) || DhtRecordAhead(record, now)) {
    return false;
  }
  const int64_t effective_expiry = EffectiveExpirySeconds(record, now);
  if (StoredExpired(effective_expiry, now)) {
    return false;
  }
  std::lock_guard lock(mutex_);
  const auto it = by_peer_id_.find(record.peer_id);
  // A higher seq held refuses it while live; one expired (not pruned yet) refuses nothing, nor one this clock now
  // finds too far ahead (it stepped back since the record was taken).
  if (it != by_peer_id_.end() && it->second.record.seq > record.seq &&
      !StoredExpired(it->second.effective_expiry_seconds, now) && !DhtRecordAhead(it->second.record, now)) {
    return false;
  }
  if (it == by_peer_id_.end() && by_peer_id_.size() >= kMaxRecords) {
    PruneExpiredLocked(now);
    if (by_peer_id_.size() >= kMaxRecords) {
      return false; // Full of still-live records — refuse rather than evict a good one.
    }
  }
  // record.peer_id must be read before record is moved-from: in `map[k] = v`, the assignment's
  // right operand (v) is sequenced before the left operand (map[k]) since C++17, so passing
  // record.peer_id directly to operator[] here would read it after std::move(record) already
  // cleared it, inserting under an empty key.
  const std::string peer_id = record.peer_id;
  by_peer_id_[peer_id] = StoredRecord{std::move(record), effective_expiry};
  return true;
}

/** Caller holds mutex_. */
void DhtRecordStore::PruneExpiredLocked(const int64_t now) {
  for (auto it = by_peer_id_.begin(); it != by_peer_id_.end();) {
    if (StoredExpired(it->second.effective_expiry_seconds, now)) {
      it = by_peer_id_.erase(it);
    } else {
      ++it;
    }
  }
}

bool DhtRecordStore::Contains(const std::string& peer_id) const {
  std::lock_guard lock(mutex_);
  const auto it = by_peer_id_.find(peer_id);
  return it != by_peer_id_.end() && !StoredExpired(it->second.effective_expiry_seconds, clocks_.WallSeconds());
}

std::vector<PeerRoutingRecord> DhtRecordStore::Snapshot() const {
  const int64_t now = clocks_.WallSeconds();
  std::lock_guard lock(mutex_);
  std::vector<PeerRoutingRecord> out;
  out.reserve(by_peer_id_.size());
  for (const auto& [peer_id, stored] : by_peer_id_) {
    (void)peer_id;
    if (!StoredExpired(stored.effective_expiry_seconds, now)) {
      out.push_back(stored.record);
    }
  }
  return out;
}

size_t DhtRecordStore::Size() const {
  const int64_t now = clocks_.WallSeconds();
  std::lock_guard lock(mutex_);
  size_t count = 0;
  for (const auto& [peer_id, stored] : by_peer_id_) {
    (void)peer_id;
    if (!StoredExpired(stored.effective_expiry_seconds, now)) {
      ++count;
    }
  }
  return count;
}

std::optional<PeerRoutingRecord> DhtRecordStore::Get(const std::string& peer_id) const {
  if (peer_id.empty()) {
    return std::nullopt;
  }
  std::lock_guard lock(mutex_);
  const auto it = by_peer_id_.find(peer_id);
  if (it == by_peer_id_.end()) {
    return std::nullopt;
  }
  const int64_t now = clocks_.WallSeconds();
  if (StoredExpired(it->second.effective_expiry_seconds, now)) {
    return std::nullopt;
  }
  return it->second.record;
}

void DhtRecordStore::Remove(const std::string& peer_id) {
  std::lock_guard lock(mutex_);
  by_peer_id_.erase(peer_id);
}

std::string DhtFoundRecords::KeyOf(const std::string& found_for, const std::string& peer_id) {
  std::string key = found_for;
  key.push_back('\0'); // neither a PeerId nor kSelf holds one
  key += peer_id;
  return key;
}

bool DhtFoundRecords::Put(const std::string& found_for, PeerRoutingRecord record) {
  if (record.peer_id.empty()) {
    return false;
  }
  const int64_t now = clocks_.WallSeconds();
  if (PeerRoutingRecordExpired(record, now) || DhtRecordAhead(record, now)) {
    return false;
  }
  const int64_t effective_expiry = EffectiveExpirySeconds(record, now);
  if (StoredExpired(effective_expiry, now)) {
    return false;
  }
  std::string key = KeyOf(found_for, record.peer_id);
  const int64_t found_ms = clocks_.SteadyMs();
  std::lock_guard lock(mutex_);
  if (const auto it = by_key_.find(key); it != by_key_.end()) {
    Entry& entry = *it->second;
    if (entry.record.seq > record.seq && !StoredExpired(entry.effective_expiry_seconds, now) &&
        !DhtRecordAhead(entry.record, now)) {
      return false;
    }
    entry.record = std::move(record);
    entry.effective_expiry_seconds = effective_expiry;
    entry.found_ms = found_ms;
    uses_.splice(uses_.begin(), uses_, it->second);
    return true;
  }
  if (by_key_.size() >= capacity_) {
    PruneExpiredLocked(now);
  }
  while (by_key_.size() >= capacity_) {
    const Entry& oldest = uses_.back();
    by_key_.erase(KeyOf(oldest.found_for, oldest.record.peer_id));
    uses_.pop_back();
  }
  uses_.push_front(Entry{found_for, std::move(record), effective_expiry, found_ms});
  by_key_.emplace(std::move(key), uses_.begin());
  return true;
}

std::optional<PeerRoutingRecord> DhtFoundRecords::Get(const std::string& found_for, const std::string& peer_id) {
  if (peer_id.empty()) {
    return std::nullopt;
  }
  const int64_t now = clocks_.WallSeconds();
  std::lock_guard lock(mutex_);
  const auto it = by_key_.find(KeyOf(found_for, peer_id));
  if (it == by_key_.end()) {
    return std::nullopt;
  }
  if (StoredExpired(it->second->effective_expiry_seconds, now)) {
    uses_.erase(it->second);
    by_key_.erase(it);
    return std::nullopt;
  }
  uses_.splice(uses_.begin(), uses_, it->second);
  return it->second->record;
}

std::optional<PeerRoutingRecord> DhtFoundRecords::GetFoundSince(const std::string& found_for,
                                                                const std::string& peer_id, const int64_t since_ms) {
  if (peer_id.empty()) {
    return std::nullopt;
  }
  {
    std::lock_guard lock(mutex_);
    const auto it = by_key_.find(KeyOf(found_for, peer_id));
    if (it == by_key_.end() || it->second->found_ms < since_ms) {
      return std::nullopt;
    }
  }
  return Get(found_for, peer_id);
}

std::vector<PeerRoutingRecord> DhtFoundRecords::Snapshot(const std::string& found_for) const {
  const int64_t now = clocks_.WallSeconds();
  std::lock_guard lock(mutex_);
  std::vector<PeerRoutingRecord> out;
  for (const Entry& entry : uses_) {
    if (entry.found_for == found_for && !StoredExpired(entry.effective_expiry_seconds, now)) {
      out.push_back(entry.record);
    }
  }
  return out;
}

std::vector<std::string> DhtFoundRecords::PeerIds(const std::string& found_for) const {
  const int64_t now = clocks_.WallSeconds();
  std::lock_guard lock(mutex_);
  std::vector<std::string> out;
  for (const Entry& entry : uses_) {
    if (entry.found_for == found_for && !StoredExpired(entry.effective_expiry_seconds, now)) {
      out.push_back(entry.record.peer_id);
    }
  }
  return out;
}

size_t DhtFoundRecords::Size() const {
  const int64_t now = clocks_.WallSeconds();
  std::lock_guard lock(mutex_);
  size_t count = 0;
  for (const Entry& entry : uses_) {
    if (!StoredExpired(entry.effective_expiry_seconds, now)) {
      ++count;
    }
  }
  return count;
}

/** Caller holds mutex_. */
void DhtFoundRecords::PruneExpiredLocked(const int64_t now) {
  for (auto it = uses_.begin(); it != uses_.end();) {
    if (StoredExpired(it->effective_expiry_seconds, now)) {
      by_key_.erase(KeyOf(it->found_for, it->record.peer_id));
      it = uses_.erase(it);
    } else {
      ++it;
    }
  }
}

DhtHeldCounts DhtRecordsHeld(const DhtRecordStore& stored, const DhtFoundRecords& found) {
  // The store is read once: each PeerId counted twice is one of that read's, so the count is never below the found
  // records, whatever either part takes or lets go between the reads.
  std::unordered_set<std::string> stored_ids;
  for (const PeerRoutingRecord& record : stored.Snapshot()) {
    stored_ids.insert(record.peer_id);
  }
  const size_t found_records = found.Size();
  size_t held_twice = 0; // found for the host and also in the store: one record to the host
  for (const std::string& peer_id : found.PeerIds(DhtFoundRecords::kSelf)) {
    held_twice += stored_ids.count(peer_id);
  }
  return DhtHeldCounts{stored_ids.size() + found_records - held_twice, found_records};
}

} // namespace pp::mesh
