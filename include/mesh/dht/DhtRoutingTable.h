#pragma once

#include "mesh/dht/DhtKey.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {

/** One routing-table entry: a DHT participant we have exchanged an authenticated RPC with. */
struct DhtContact {
  std::string peer_id;
  DhtKey key{};
  /** Where to dial it (an ADP multiaddr). */
  std::string multiaddr;
  int64_t last_heard_ms = 0;
};

/**
 * A peer a `closer_peers` hint named, waiting to be pinged into its bucket (docs/DHT.md § 4.2a). Not an entry: nobody
 * walks to it or names it until its own pong says it takes part.
 */
struct DhtCandidate {
  std::string peer_id;
  /** The hint's address (`/p2p/<peer_id>`): dialled only by the walk's rules for a hint. */
  std::string multiaddr;
  /** The PeerId of the server whose answer named it: one candidate a bucket from each. */
  std::string hinted_by;
  int64_t noted_ms = 0;
  /** Its ping is in flight (one a bucket). */
  bool pinging = false;
};

/**
 * Kademlia routing table (docs/DHT.md § 4.2): 256 buckets of up to `k` contacts by XOR distance
 * from our own key, in memory.
 *
 * - **Admission** is the caller's: only a peer that answered an authenticated DHT RPC is `NoteHeard`.
 *   A `closer_peers` hint is never an entry by itself.
 * - **Full bucket:** the oldest entry stays when it is alive; the newcomer waits in a small
 *   replacement list and the caller pings the oldest (`HeardResult::ping`). `Remove` (the record
 *   holds it down, or the ping went unanswered) lets the most recent replacement in.
 * - **Diversity:** at most `kMaxPerSubnet` entries per IPv4 /24 (IPv6 /48) per bucket, read from the parsed address
 *   (`NetworkOfEndpoint`), so another spelling of one network is that network.
 * - **Candidates** (§ 4.2a): peers the host's own walks were told of, at a direct address of at most
 *   `kCandidateAddrMaxBytes`; up to `kCandidates` a bucket, at most one from each hinting server and `kMaxPerSubnet`
 *   from one subnet; a full list refuses newcomers; each ages out after `kCandidateAgeMs`, pinged or not.
 *   `TakeCandidateToPing` hands one out, at random, for a bucket with room, one a bucket at a time and at most
 *   `kCandidatePingsPerMinute` in all; only the caller's authenticated pong admits it (`NoteHeard`). A full bucket
 *   that holds one makes room as a newcomer would: `TakeQuietBehindCandidates` hands out its oldest entry for the
 *   caller's quiet ping once it has been quiet long enough, within the same pace.
 *
 * Thread-safe: the server's workers and the client's callbacks share one table.
 */
class DhtRoutingTable {
public:
  static constexpr size_t kDefaultK = 20;
  static constexpr size_t kMaxPerSubnet = 2;
  static constexpr size_t kReplacements = 8;
  /** Candidates a bucket (§ 4.2a). */
  static constexpr size_t kCandidates = 8;
  /** A candidate not pinged within this long goes. */
  static constexpr int64_t kCandidateAgeMs = 60LL * 60 * 1000;
  /** Candidate pings handed out a minute, all buckets together. */
  static constexpr size_t kCandidatePingsPerMinute = 4;
  /** A candidate's address is at most this long (an ADP address is about 120). */
  static constexpr size_t kCandidateAddrMaxBytes = 256;

  enum class Noted {
    /** Waiting in its bucket's candidates. */
    Added,
    /**
     * Not taken: ourselves, not a PeerId, an address that is not a direct ADP one of at most `kCandidateAddrMaxBytes`
     * (a hostname, a relayed one), an entry (or replacement) already, a candidate already, one from this server
     * already in that bucket, its subnet's share of the candidates taken, or the list full.
     */
    Refused,
  };

  enum class Heard {
    /** New in its bucket. */
    Added,
    /** Already there: its address and time are refreshed. */
    Updated,
    /** Bucket full: waiting as a replacement; ping `HeardResult::ping` (the bucket's oldest). */
    Pending,
    /** Not admitted: ourselves, not a PeerId, or its subnet already fills its share of the bucket. */
    Rejected,
  };
  struct HeardResult {
    Heard heard = Heard::Rejected;
    std::optional<DhtContact> ping;
  };

  /** No self yet (`Valid()` false) until `Reset`. */
  explicit DhtRoutingTable(size_t k = kDefaultK);
  DhtRoutingTable(const std::string& self_peer_id, size_t k = kDefaultK);

  DhtRoutingTable(const DhtRoutingTable&) = delete;
  DhtRoutingTable& operator=(const DhtRoutingTable&) = delete;

  /**
   * Start over around `self_peer_id` (empty: no self) with buckets of `k` (0: keep the current);
   * a no-op when both are already ours.
   */
  void Reset(const std::string& self_peer_id, size_t k = 0);
  size_t K() const;
  bool Valid() const;
  /** Our own key (all zero before `Reset`). */
  DhtKey SelfKey() const;

  /** `peer_id` answered an authenticated DHT RPC (or sent one): admit or refresh it. */
  HeardResult NoteHeard(const std::string& peer_id, const std::string& multiaddr, int64_t now_ms);
  /** Drop `peer_id` (gone, or a ping went unanswered); the bucket's newest replacement moves in. */
  void Remove(const std::string& peer_id);

  /** A hint from `hinted_by`'s answer named `peer_id` at `multiaddr` (§ 4.2a): a candidate, if the rules allow. */
  Noted NoteCandidate(const std::string& peer_id, const std::string& multiaddr, const std::string& hinted_by,
                      int64_t now_ms);
  /**
   * A candidate to ping now, marked in flight, or none: from a bucket with room (fewer than `k` entries) and no
   * candidate ping in flight, picked by `random` among those buckets and then among its candidates; none once
   * `kCandidatePingsPerMinute` were handed out in the minute from the first. Aged ones go first.
   */
  std::optional<DhtCandidate> TakeCandidateToPing(int64_t now_ms, uint64_t random);
  /**
   * Its ping ended: the candidate goes (admitted by `NoteHeard`, or never pinged again), or, `keep` (this host did not
   * send the ping), waits for another turn.
   */
  void CandidatePinged(const std::string& peer_id, bool keep);
  /**
   * The oldest entry of a full bucket holding a live candidate, not heard from for `quiet_ms`: due for the caller's
   * quiet ping, as a newcomer heard from would make it (docs/DHT.md § 4.2a). Not one `pinging` names (its ping is
   * out); picked by `random` among those buckets; counted in `kCandidatePingsPerMinute` with the candidates' pings.
   */
  std::optional<DhtContact> TakeQuietBehindCandidates(int64_t now_ms, int64_t quiet_ms, uint64_t random,
                                                      const std::function<bool(const std::string&)>& pinging);
  /** The candidates of bucket `index` (0–255), aged ones left out. */
  std::vector<DhtCandidate> CandidatesInBucket(int index, int64_t now_ms) const;
  /** All candidates, in every bucket. */
  size_t CandidateCount() const;

  /** Up to `n` contacts closest to `target`, closest first; never `exclude_peer_id`. */
  std::vector<DhtContact> Closest(const DhtKey& target, size_t n, const std::string& exclude_peer_id = {}) const;
  /** The contact for `peer_id`, if it is one. */
  std::optional<DhtContact> Find(const std::string& peer_id) const;
  /** The contacts in bucket `index` (0–255). */
  std::vector<DhtContact> InBucket(int index) const;
  /** Buckets with contacts, none heard from since `older_than_ms` (refresh candidates). */
  std::vector<int> StaleBuckets(int64_t older_than_ms) const;
  size_t Size() const;
  bool Contains(const std::string& peer_id) const;

private:
  struct Bucket {
    std::vector<DhtContact> contacts;     // oldest heard first
    std::vector<DhtContact> replacements; // newest last
    std::vector<DhtCandidate> candidates; // oldest first
  };

  static void AgeCandidatesLocked(Bucket& bucket, int64_t now_ms);

  static std::string SubnetOf(const std::string& multiaddr);
  Bucket* BucketOfLocked(const std::string& peer_id, std::optional<DhtKey>* key_out = nullptr);

  mutable std::mutex mutex_;
  std::optional<DhtKey> self_key_;
  std::string self_peer_id_;
  size_t k_;
  std::array<Bucket, 256> buckets_;
  /** The minute `kCandidatePingsPerMinute` counts in: from its first ping handed out. */
  int64_t ping_minute_start_ms_ = 0;
  size_t pings_this_minute_ = 0;
};

} // namespace pp::mesh
