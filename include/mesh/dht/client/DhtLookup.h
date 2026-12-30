#pragma once

#include "mesh/dht/DhtClocks.h"
#include "mesh/dht/DhtKey.h"
#include "mesh/dht/DhtTypes.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pp::mesh {

/** Someone to ask in a lookup: a dial key, its DHT key when it is a PeerId, and a hinted address. */
struct DhtLookupCandidate {
  std::string peer_key;
  std::optional<DhtKey> key;
  /** From a `closer_peers` hint or the routing table; empty for the configured query peers. */
  std::string hint_addr;
  /** Asked again at `hint_addr` after an ask at another address failed: the peer may have moved. */
  bool after_failure = false;
};

/** What one asked peer answered, already checked by the asker. */
struct DhtLookupAnswer {
  /** A record for the target that verified (signature, PeerId binding, not expired). */
  std::optional<PeerRoutingRecord> record;
  /** The record came from its own subject (beats any other at any seq). */
  bool self_answer = false;
  std::vector<DhtCloserPeer> closer;
};

/**
 * How one ask ended: an answer, nothing (the peer failed: silent, refused, gone), or not asked at all — this host
 * refused the ask itself before anything reached the peer (its own dial caps or pace). Not asked is no fact about the
 * peer: it is not failed, and no address a hint gives is tried for it.
 */
struct DhtLookupReply {
  std::optional<DhtLookupAnswer> answer;
  bool not_asked = false;

  DhtLookupReply() = default;
  DhtLookupReply(std::nullopt_t) {}
  DhtLookupReply(DhtLookupAnswer a) : answer(std::move(a)) {}
  DhtLookupReply(std::optional<DhtLookupAnswer> a) : answer(std::move(a)) {}
  static DhtLookupReply NotAsked() {
    DhtLookupReply reply;
    reply.not_asked = true;
    return reply;
  }
};

/**
 * One iterative Kademlia lookup (docs/DHT.md § 4.4): a shortlist ordered by XOR distance to the
 * target; `alpha` asks in flight to the closest not yet asked; `closer_peers` hints join the
 * shortlist (deduplicated, minus `skip`; a peer that failed is asked again at an address a hint gives that it was
 * not asked at, `kRetriesPerLookup` such asks a lookup, beside `max_asks` and after the peers never asked). It stops
 * issuing once a valid record has arrived (unless
 * `stop_at_record` is off — a walk to the k closest, for publishing and refresh), the k closest
 * known have all answered or failed (or were not asked: DhtLookupReply::NotAsked), `max_asks` were sent, or `budget`
 * has passed — and finishes
 * when the asks in flight settle, with the best record (a self answer first, else the highest seq)
 * and the k closest that answered.
 *
 * Transport-free: `ask` does the RPC and the checks. It may answer inline. Thread-safe.
 */
class DhtLookup : public std::enable_shared_from_this<DhtLookup> {
public:
  /**
   * Asks again of peers that failed, at addresses hints gave (a peer that moved), in one lookup. Counted apart from
   * `max_asks`, and asked only with the slots the peers never asked leave free, so they never take those peers' turn.
   */
  static constexpr size_t kRetriesPerLookup = 3;
  /**
   * The addresses kept for one peer from hints, not yet asked: in order of arrival, each server that answered naming
   * at most one (so one server cannot fill them), later ones dropped. A retry asks first at the one the most servers
   * named, the earliest on a tie. A lookup keeps at most this many per peer in its shortlist, and asks again at most
   * kRetriesPerLookup of all it keeps: one server that answers first, alone in naming each, can spend those.
   */
  static constexpr size_t kHintedPerPeer = 3;
  struct Limits {
    size_t alpha = 3;
    size_t k = 20;
    size_t max_asks = 30;
    std::chrono::milliseconds budget{8000};
    /** Its owner's clocks (CS028): `budget` is measured on the steady one. */
    DhtClocks clocks;
    /** Off: ask only the seeds (a Client never walks strangers — DHT.md D2). */
    bool follow_hints = true;
    /** Off: a record does not end the walk (publishing, refresh). */
    bool stop_at_record = true;
    /**
     * Set: a record at or below this `seq` counts as none found (it neither ends the walk nor is its outcome), so the
     * walk goes on to the closest for a newer one (a lookup after a miss, docs/DHT.md § 4.4).
     */
    std::optional<int64_t> seq_floor;

    /** A lookup with k closest (`mesh.dht.k_bucket_size`). */
    static Limits ForK(const size_t k) {
      Limits limits;
      limits.k = k > 0 ? k : limits.k;
      return limits;
    }
    /** A walk to the k closest (publishing, refresh): it needs at least k asks, plus the way there. */
    static Limits WalkToClosest(const size_t k = 20) {
      Limits limits = ForK(k);
      limits.stop_at_record = false;
      limits.max_asks = std::max<size_t>(3 * limits.k, limits.max_asks);
      return limits;
    }
  };
  struct Outcome {
    std::optional<PeerRoutingRecord> record;
    /** Up to k peer_keys that answered, closest to the target first. */
    std::vector<std::string> closest;
    size_t asked = 0;
    size_t answered = 0;
    /** Of `asked`, those this host refused itself (DhtLookupReply::NotAsked): nothing reached the peer. */
    size_t not_asked = 0;
    /**
     * One of the k closest it knew at the end was not asked: it did not look everywhere it would have, so no record is
     * not a miss (docs/DHT.md § 4.4).
     */
    bool not_looked = false;
  };
  using AnswerCb = std::function<void(DhtLookupReply)>;
  using Ask = std::function<void(const DhtLookupCandidate&, AnswerCb)>;
  using Skip = std::function<bool(const std::string& peer_id)>;
  /** A hint left out, by the peer and the address it names (a peer may be held at one address and asked at another). */
  using SkipAt = std::function<bool(const std::string& peer_id, const std::string& address)>;
  using Done = std::function<void(Outcome)>;

  static void Run(const std::string& target_peer_id, std::vector<DhtLookupCandidate> seeds, Limits limits, Ask ask,
                  Skip skip, Done done);
  /** As Run, its hints judged by the peer and the address each names. */
  static void RunSkippingAt(const std::string& target_peer_id, std::vector<DhtLookupCandidate> seeds, Limits limits,
                            Ask ask, SkipAt skip, Done done);

  /** Use `Run`. */
  DhtLookup(const std::string& target_peer_id, Limits limits, Ask ask, Skip skip, Done done);

private:
  /** NotAsked: this host refused the ask itself; out of the walk like a failed peer, but never asked again. */
  enum class State { Fresh, Asking, Answered, Failed, NotAsked };
  struct Entry {
    DhtLookupCandidate candidate;
    State state = State::Fresh;
    /** The addresses it was asked at or is to be: its first, then those hints gave after a failure. */
    std::vector<std::string> addresses;
    struct Hinted {
      std::string address;
      size_t named_by = 0; // servers that named it
    };
    /** Other addresses hints named it at, not yet asked (kHintedPerPeer), in order of arrival. */
    std::vector<Hinted> hinted;
    /** The servers whose hints named it at an address (its first one too): each counts once. */
    std::vector<std::string> hinted_by;
  };

  /** `from`: the server whose answer hinted it (empty for a seed). */
  void AddLocked(DhtLookupCandidate candidate, const std::string& from = {});
  /** A peer that failed, with an address a hint named it at and a retry left: due to be asked there. */
  void RetryIfDueLocked(Entry& entry);
  void Pump();
  void OnAnswer(const std::string& peer_key, DhtLookupReply reply);
  bool StopIssuingLocked() const;

  std::optional<DhtKey> target_key_;
  Limits limits_;
  Ask ask_;
  SkipAt skip_;
  Done done_;
  /** Steady ms: the start, plus the budget. */
  int64_t deadline_ms_ = 0;

  std::mutex mutex_;
  /** Closest first; unkeyed entries (non-PeerId dial keys) last, in arrival order. */
  std::vector<Entry> shortlist_;
  std::unordered_set<std::string> seen_; // peer_keys ever added (dedupe)
  size_t inflight_ = 0;
  size_t asked_ = 0;       // first asks, held to max_asks
  size_t retries_ = 0;     // asks again after a failure, held to kRetriesPerLookup (counted when one is due)
  size_t asked_again_ = 0; // of those, the ones sent
  size_t answered_ = 0;
  size_t not_asked_ = 0;
  std::optional<PeerRoutingRecord> best_self_;
  std::optional<PeerRoutingRecord> best_other_;
  bool finished_ = false;
};

} // namespace pp::mesh
