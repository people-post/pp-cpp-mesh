#include "mesh/dht/DhtRoutingTable.h"

#include "amp/link/AdpMultiaddr.h"
#include "mesh/dht/DhtNetwork.h"

#include <algorithm>

namespace pp::mesh {

DhtRoutingTable::DhtRoutingTable(const size_t k) : k_(k > 0 ? k : kDefaultK) {}

DhtRoutingTable::DhtRoutingTable(const std::string& self_peer_id, const size_t k) : DhtRoutingTable(k) {
  Reset(self_peer_id);
}

void DhtRoutingTable::Reset(const std::string& self_peer_id, const size_t k) {
  std::lock_guard lock(mutex_);
  const size_t new_k = k > 0 ? k : k_;
  if (self_key_ && self_peer_id == self_peer_id_ && new_k == k_) {
    return;
  }
  k_ = new_k;
  self_key_ = self_peer_id.empty() ? std::nullopt : DhtKeyOfPeerId(self_peer_id);
  self_peer_id_ = self_peer_id;
  for (Bucket& bucket : buckets_) {
    bucket = Bucket{};
  }
  ping_minute_start_ms_ = 0;
  pings_this_minute_ = 0;
}

size_t DhtRoutingTable::K() const {
  std::lock_guard lock(mutex_);
  return k_;
}

bool DhtRoutingTable::Valid() const {
  std::lock_guard lock(mutex_);
  return self_key_.has_value();
}

DhtKey DhtRoutingTable::SelfKey() const {
  std::lock_guard lock(mutex_);
  return self_key_.value_or(DhtKey{});
}

DhtRoutingTable::Bucket* DhtRoutingTable::BucketOfLocked(const std::string& peer_id, std::optional<DhtKey>* key_out) {
  if (!self_key_ || peer_id.empty() || peer_id == self_peer_id_) {
    return nullptr;
  }
  const auto key = DhtKeyOfPeerId(peer_id);
  const int index = key ? DhtBucketIndex(*self_key_, *key) : -1;
  if (index < 0) {
    return nullptr;
  }
  if (key_out) {
    *key_out = key;
  }
  return &buckets_[static_cast<size_t>(index)];
}

std::string DhtRoutingTable::SubnetOf(const std::string& multiaddr) {
  // The parsed address's /24 (/48): "1.2.03.4" and "1.2.3.4" are one network. A hostname, or an address that is not
  // an ADP one, has none (no cap; never a candidate's).
  auto parsed = pp::amp::ParseAdpMultiaddr(multiaddr);
  if (!parsed || parsed->IsHostname()) {
    return {};
  }
  return NetworkOfEndpoint(parsed->endpoint);
}

bool DhtRoutingTable::NetworkFullLocked(const std::vector<DhtContact>& contacts, const std::string& network,
                                        const std::string& except_peer_id) {
  if (network.empty()) {
    return false;
  }
  const auto same = std::count_if(contacts.begin(), contacts.end(), [&](const DhtContact& c) {
    return c.network == network && c.peer_id != except_peer_id;
  });
  return static_cast<size_t>(same) >= kMaxPerSubnet;
}

void DhtRoutingTable::MoveReplacementInLocked(Bucket& bucket) const {
  if (bucket.contacts.size() >= k_) {
    return;
  }
  // Its network's share as it is now: the entries may have moved since it was heard.
  for (auto it = bucket.replacements.rbegin(); it != bucket.replacements.rend(); ++it) {
    if (!NetworkFullLocked(bucket.contacts, it->network)) {
      bucket.contacts.push_back(std::move(*it));
      bucket.replacements.erase(std::next(it).base());
      return;
    }
  }
}

DhtRoutingTable::HeardResult DhtRoutingTable::NoteHeard(const std::string& peer_id, const std::string& multiaddr,
                                                        const std::string& network, const int64_t now_ms) {
  std::lock_guard lock(mutex_);
  return NoteHeardLocked(peer_id, multiaddr, network, /*network_needed=*/true, now_ms);
}

DhtRoutingTable::HeardResult DhtRoutingTable::NoteHeard(const std::string& peer_id, const std::string& multiaddr,
                                                        const int64_t now_ms) {
  std::lock_guard lock(mutex_);
  // The address's own network: a hostname, or an address that is not an ADP one, has none (held to no share). No
  // address: an entry keeps the one it has, and anyone else is refused.
  std::string network = SubnetOf(multiaddr);
  if (multiaddr.empty()) {
    const Bucket* bucket = BucketOfLocked(peer_id);
    const auto it = bucket ? std::find_if(bucket->contacts.begin(), bucket->contacts.end(),
                                          [&](const DhtContact& c) { return c.peer_id == peer_id; })
                           : std::vector<DhtContact>::const_iterator{};
    if (!bucket || it == bucket->contacts.end()) {
      return {};
    }
    network = it->network;
  }
  return NoteHeardLocked(peer_id, multiaddr, network, /*network_needed=*/false, now_ms);
}

DhtRoutingTable::HeardResult DhtRoutingTable::NoteHeardLocked(const std::string& peer_id, const std::string& multiaddr,
                                                              const std::string& network, const bool network_needed,
                                                              const int64_t now_ms) {
  HeardResult result;
  std::optional<DhtKey> key;
  Bucket* found = BucketOfLocked(peer_id, &key);
  if (!found || (network_needed && network.empty())) {
    return result;
  }
  Bucket& bucket = *found;
  auto same = [&](const DhtContact& c) { return c.peer_id == peer_id; };
  // Heard from itself: no longer only a hint (an entry, or a replacement, or refused for its network as one).
  std::erase_if(bucket.candidates, [&](const DhtCandidate& c) { return c.peer_id == peer_id; });
  if (auto it = std::find_if(bucket.contacts.begin(), bucket.contacts.end(), same); it != bucket.contacts.end()) {
    // Counted under the network it is heard from on now: one that holds its share without it takes it out.
    if (NetworkFullLocked(bucket.contacts, network, peer_id)) {
      bucket.contacts.erase(it);
      MoveReplacementInLocked(bucket);
      return result; // Rejected: it left
    }
    DhtContact contact = *it;
    contact.last_heard_ms = now_ms;
    contact.network = network;
    if (!multiaddr.empty()) {
      contact.multiaddr = multiaddr;
    }
    bucket.contacts.erase(it);
    bucket.contacts.push_back(std::move(contact)); // most recently heard last
    result.heard = Heard::Updated;
    return result;
  }
  DhtContact contact{peer_id, *key, multiaddr, now_ms, network};
  if (auto it = std::find_if(bucket.replacements.begin(), bucket.replacements.end(), same);
      it != bucket.replacements.end()) {
    // A replacement, by an entry's rule: on a network that holds its share it leaves the list; else it is counted
    // under the network it is heard from on now, and keeps its address when the word names none.
    if (multiaddr.empty()) {
      contact.multiaddr = it->multiaddr;
    }
    bucket.replacements.erase(it);
    if (NetworkFullLocked(bucket.contacts, network)) {
      return result; // Rejected: it left
    }
  } else if (multiaddr.empty() || NetworkFullLocked(bucket.contacts, network)) {
    return result; // Rejected: nowhere to dial it, or its network holds its share of this bucket
  }
  if (bucket.contacts.size() < k_) {
    bucket.contacts.push_back(std::move(contact));
    result.heard = Heard::Added;
    return result;
  }
  // Full: keep the long-lived entries; the newcomer waits, the oldest gets pinged.
  bucket.replacements.push_back(std::move(contact));
  if (bucket.replacements.size() > kReplacements) {
    bucket.replacements.erase(bucket.replacements.begin());
  }
  result.heard = Heard::Pending;
  result.ping = bucket.contacts.front();
  return result;
}

void DhtRoutingTable::Remove(const std::string& peer_id) {
  std::lock_guard lock(mutex_);
  Bucket* found = BucketOfLocked(peer_id);
  if (!found) {
    return;
  }
  Bucket& bucket = *found;
  auto same = [&](const DhtContact& c) { return c.peer_id == peer_id; };
  const auto before = bucket.contacts.size();
  std::erase_if(bucket.contacts, same);
  std::erase_if(bucket.replacements, same);
  if (bucket.contacts.size() < before) {
    MoveReplacementInLocked(bucket);
  }
}

void DhtRoutingTable::AgeCandidatesLocked(Bucket& bucket, const int64_t now_ms) {
  // Pinged or not: a ping whose end never came frees its bucket's turn at the age.
  std::erase_if(bucket.candidates, [&](const DhtCandidate& c) { return now_ms - c.noted_ms >= kCandidateAgeMs; });
}

DhtRoutingTable::Noted DhtRoutingTable::NoteCandidate(const std::string& peer_id, const std::string& multiaddr,
                                                      const std::string& hinted_by, const int64_t now_ms) {
  std::lock_guard lock(mutex_);
  Bucket* found = BucketOfLocked(peer_id);
  // A direct ADP address of a bounded length, whose subnet is read: no hostname, no relay the server chose.
  if (!found || hinted_by.empty() || multiaddr.size() > kCandidateAddrMaxBytes || SubnetOf(multiaddr).empty()) {
    return Noted::Refused;
  }
  Bucket& bucket = *found;
  AgeCandidatesLocked(bucket, now_ms);
  const auto is_peer = [&](const auto& c) { return c.peer_id == peer_id; };
  if (std::any_of(bucket.contacts.begin(), bucket.contacts.end(), is_peer) ||
      std::any_of(bucket.replacements.begin(), bucket.replacements.end(), is_peer) ||
      std::any_of(bucket.candidates.begin(), bucket.candidates.end(), is_peer)) {
    return Noted::Refused; // known already: a hint never moves an entry's (or a candidate's) address
  }
  if (bucket.candidates.size() >= kCandidates ||
      std::any_of(bucket.candidates.begin(), bucket.candidates.end(),
                  [&](const DhtCandidate& c) { return c.hinted_by == hinted_by; })) {
    return Noted::Refused; // full until one goes; one a bucket from each server, across walks
  }
  const std::string subnet = SubnetOf(multiaddr);
  const auto same_subnet = std::count_if(bucket.candidates.begin(), bucket.candidates.end(),
                                         [&](const DhtCandidate& c) { return SubnetOf(c.multiaddr) == subnet; });
  if (static_cast<size_t>(same_subnet) >= kMaxPerSubnet) {
    return Noted::Refused;
  }
  bucket.candidates.push_back(DhtCandidate{peer_id, multiaddr, hinted_by, now_ms, false});
  return Noted::Added;
}

std::optional<DhtCandidate> DhtRoutingTable::TakeCandidateToPing(const int64_t now_ms, const uint64_t random) {
  std::lock_guard lock(mutex_);
  if (now_ms - ping_minute_start_ms_ >= 60'000) {
    ping_minute_start_ms_ = now_ms;
    pings_this_minute_ = 0;
  }
  if (pings_this_minute_ >= kCandidatePingsPerMinute) {
    return std::nullopt;
  }
  std::vector<Bucket*> ready;
  for (Bucket& bucket : buckets_) {
    AgeCandidatesLocked(bucket, now_ms);
    if (!bucket.candidates.empty() && bucket.contacts.size() < k_ &&
        std::none_of(bucket.candidates.begin(), bucket.candidates.end(),
                     [](const DhtCandidate& c) { return c.pinging; })) {
      ready.push_back(&bucket);
    }
  }
  if (ready.empty()) {
    return std::nullopt;
  }
  Bucket& bucket = *ready[random % ready.size()];
  DhtCandidate& picked = bucket.candidates[(random / ready.size()) % bucket.candidates.size()];
  picked.pinging = true;
  if (pings_this_minute_++ == 0) {
    ping_minute_start_ms_ = now_ms;
  }
  return picked;
}

std::vector<DhtContact> DhtRoutingTable::TakeFailedAskPings(const std::vector<std::string>& peer_ids,
                                                            const int64_t now_ms) {
  std::lock_guard lock(mutex_);
  if (now_ms - failed_ping_minute_start_ms_ >= 60'000) {
    failed_ping_minute_start_ms_ = now_ms;
    failed_pings_this_minute_ = 0;
  }
  std::vector<DhtContact> to_ping;
  for (const std::string& peer_id : peer_ids) {
    if (failed_pings_this_minute_ >= kFailedAskPingsPerMinute) {
      break;
    }
    const Bucket* bucket = BucketOfLocked(peer_id);
    if (!bucket) {
      continue;
    }
    const auto it = std::find_if(bucket->contacts.begin(), bucket->contacts.end(),
                                 [&](const DhtContact& c) { return c.peer_id == peer_id; });
    if (it == bucket->contacts.end() ||
        std::any_of(to_ping.begin(), to_ping.end(), [&](const DhtContact& c) { return c.peer_id == peer_id; })) {
      continue;
    }
    if (failed_pings_this_minute_++ == 0) {
      failed_ping_minute_start_ms_ = now_ms;
    }
    to_ping.push_back(*it);
  }
  return to_ping;
}

void DhtRoutingTable::CandidatePinged(const std::string& peer_id, const bool keep) {
  std::lock_guard lock(mutex_);
  Bucket* found = BucketOfLocked(peer_id);
  if (!found) {
    return;
  }
  const auto it = std::find_if(found->candidates.begin(), found->candidates.end(),
                               [&](const DhtCandidate& c) { return c.peer_id == peer_id; });
  if (it == found->candidates.end()) {
    return;
  }
  if (keep) {
    it->pinging = false; // its age and the minute's cap still bound it
  } else {
    found->candidates.erase(it);
  }
}

std::vector<DhtCandidate> DhtRoutingTable::CandidatesInBucket(const int index, const int64_t now_ms) const {
  std::lock_guard lock(mutex_);
  if (index < 0 || static_cast<size_t>(index) >= buckets_.size()) {
    return {};
  }
  Bucket copy = buckets_[static_cast<size_t>(index)];
  AgeCandidatesLocked(copy, now_ms);
  return copy.candidates;
}

size_t DhtRoutingTable::CandidateCount() const {
  std::lock_guard lock(mutex_);
  size_t n = 0;
  for (const Bucket& bucket : buckets_) {
    n += bucket.candidates.size();
  }
  return n;
}

std::vector<DhtContact> DhtRoutingTable::Closest(const DhtKey& target, const size_t n,
                                                 const std::string& exclude_peer_id) const {
  std::vector<DhtContact> all;
  {
    std::lock_guard lock(mutex_);
    for (const Bucket& bucket : buckets_) {
      for (const DhtContact& c : bucket.contacts) {
        if (c.peer_id != exclude_peer_id) {
          all.push_back(c);
        }
      }
    }
  }
  const size_t take = std::min(n, all.size());
  std::partial_sort(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(take), all.end(),
                    [&](const DhtContact& a, const DhtContact& b) { return DhtCloser(target, a.key, b.key); });
  all.resize(take);
  return all;
}

std::vector<DhtContact> DhtRoutingTable::InBucket(const int index) const {
  std::lock_guard lock(mutex_);
  if (index < 0 || static_cast<size_t>(index) >= buckets_.size()) {
    return {};
  }
  return buckets_[static_cast<size_t>(index)].contacts;
}

std::vector<int> DhtRoutingTable::StaleBuckets(const int64_t older_than_ms) const {
  std::lock_guard lock(mutex_);
  std::vector<int> stale;
  for (size_t i = 0; i < buckets_.size(); ++i) {
    const auto& contacts = buckets_[i].contacts;
    if (!contacts.empty() && std::all_of(contacts.begin(), contacts.end(),
                                         [&](const DhtContact& c) { return c.last_heard_ms < older_than_ms; })) {
      stale.push_back(static_cast<int>(i));
    }
  }
  return stale;
}

size_t DhtRoutingTable::Size() const {
  std::lock_guard lock(mutex_);
  size_t n = 0;
  for (const Bucket& bucket : buckets_) {
    n += bucket.contacts.size();
  }
  return n;
}

bool DhtRoutingTable::Contains(const std::string& peer_id) const {
  return Find(peer_id).has_value();
}

std::optional<DhtContact> DhtRoutingTable::Find(const std::string& peer_id) const {
  std::lock_guard lock(mutex_);
  for (const Bucket& bucket : buckets_) {
    for (const DhtContact& c : bucket.contacts) {
      if (c.peer_id == peer_id) {
        return c;
      }
    }
  }
  return std::nullopt;
}

std::optional<DhtContact> DhtRoutingTable::FindKnown(const std::string& peer_id) const {
  std::lock_guard lock(mutex_);
  for (const Bucket& bucket : buckets_) {
    for (const std::vector<DhtContact>* list : {&bucket.contacts, &bucket.replacements}) {
      for (const DhtContact& c : *list) {
        if (c.peer_id == peer_id) {
          return c;
        }
      }
    }
  }
  return std::nullopt;
}

bool DhtRoutingTable::Readdress(const std::string& peer_id, const std::string& multiaddr, const std::string& network) {
  std::lock_guard lock(mutex_);
  Bucket* bucket = BucketOfLocked(peer_id);
  if (!bucket || multiaddr.empty() || network.empty()) {
    return false;
  }
  const auto same = [&](const DhtContact& c) { return c.peer_id == peer_id; };
  if (auto it = std::find_if(bucket->contacts.begin(), bucket->contacts.end(), same); it != bucket->contacts.end()) {
    if (NetworkFullLocked(bucket->contacts, network, peer_id)) {
      bucket->contacts.erase(it);
      MoveReplacementInLocked(*bucket);
      return false; // it left: its network holds its share without it
    }
    it->multiaddr = multiaddr;
    it->network = network;
    return true;
  }
  // A replacement, by the same rule: on a network that holds its share it leaves the list; else it waits there.
  if (auto it = std::find_if(bucket->replacements.begin(), bucket->replacements.end(), same);
      it != bucket->replacements.end()) {
    if (NetworkFullLocked(bucket->contacts, network)) {
      bucket->replacements.erase(it);
      return false; // it left
    }
    it->multiaddr = multiaddr;
    it->network = network;
    return true;
  }
  return false;
}

} // namespace pp::mesh
