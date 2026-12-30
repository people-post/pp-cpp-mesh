#pragma once

#include "mesh/dht/DhtTypes.h"
#include "mesh/reach/PeerReachRecord.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace pp::mesh {

/**
 * Choosing peers for a job from the record (docs/PEER_REACH.md § 5): enough live ones, a few cold
 * dials a round, none spent on a peer known gone.
 */

/** Rendezvous: how many live relays are enough, and the cold dials one round may spend. */
inline constexpr std::size_t kRendezvousLiveTarget = 2;
inline constexpr std::size_t kReachMaxColdDialsPerRound = 3;

/** One candidate as selection sees it; the order they are given in is the policy's. */
struct ReachCandidate {
  std::string peer_id;
  /** A link to it is up now. */
  bool connected = false;
  PeerReachFacts facts;
};

struct ReachSelection {
  /** Up now, in policy order: used as they are. */
  std::vector<std::string> connected;
  /**
   * To dial, best first: `must_dial`, then the record's Live (latest success first), then the rest
   * in policy order, then those unanswered lately (ReachUnansweredLately; Live, then the rest, the same way).
   * At most `max_cold`; only `must_dial` once `connected` meets the target.
   */
  std::vector<std::string> cold;
  /** Down before their retry time: not dialed for the job. */
  std::vector<std::string> down;
};

/** The record says not to dial it for a job now. */
inline bool ReachHeldDown(const PeerReachFacts& facts, const int64_t now_ms) {
  return facts.state == PeerReachState::Down && now_ms < facts.retry_at_ms;
}

/** How long a dial unanswered while nobody outside was heard orders its peer last: a counted failure's first hold. */
inline constexpr int64_t kReachUnansweredLatelyMs = PeerReachRecord::kRetryFirstMs;

/**
 * A dial at a proved address went unanswered, while nobody outside was heard, less than kReachUnansweredLatelyMs ago
 * (PeerReachFacts::unanswered_at_ms): an order, never a hold. A time of 0 (none) or later than `now_ms` says nothing.
 */
inline bool ReachUnansweredLately(const PeerReachFacts& facts, const int64_t now_ms) {
  return facts.unanswered_at_ms > 0 && facts.unanswered_at_ms <= now_ms &&
         now_ms - facts.unanswered_at_ms < kReachUnansweredLatelyMs;
}

/** Failures in a row a held-down peer has before it is gone from the DHT's table (ReachGone). */
inline constexpr int kReachGoneFailsInRow = 2;
/**
 * How long after the row's first failure its last must be for the peer to be gone (ReachGone): the shortest hold.
 * One reach (its redials, a dial it left out) or two jobs dialing at once take their failures within seconds.
 */
inline constexpr int64_t kReachGoneSpanMs = PeerReachRecord::kRetryRefusedMs;

/**
 * Held down, with a second failure in a row at least kReachGoneSpanMs after the row's first: the DHT's table lets it
 * go (AmpDhtProtocolConfig::reach_gone, docs/DHT.md § 4.2). Failures closer together only pass it over until its
 * retry time.
 */
inline bool ReachGone(const PeerReachFacts& facts, const int64_t now_ms) {
  return ReachHeldDown(facts, now_ms) && facts.fails_in_row >= kReachGoneFailsInRow &&
         facts.last_fail_ms - facts.down_since_ms >= kReachGoneSpanMs;
}

/**
 * The DHT's liveness from the reach record (docs/DHT.md § 4.2): `reach_held_down` (ReachHeldDown), `reach_gone`
 * (ReachGone) and `reach_mark` (the failures in a row and where the last was taken), each read from `facts` (as
 * MeshConnectivity::ReachFacts gives them) at `now`, the record's clock.
 */
inline void WireDhtReach(AmpDhtProtocolConfig& config, std::function<PeerReachFacts(const std::string&)> facts,
                         std::function<int64_t()> now = &PeerReachRecord::NowMs) {
  config.reach_held_down = [facts, now](const std::string& peer_id) { return ReachHeldDown(facts(peer_id), now()); };
  config.reach_gone = [facts, now](const std::string& peer_id) { return ReachGone(facts(peer_id), now()); };
  config.reach_mark = [facts = std::move(facts)](const std::string& peer_id) {
    PeerReachFacts f = facts(peer_id);
    return DhtReachMark{f.fails_in_row, std::move(f.failed_at)};
  };
}

/**
 * `must_dial` (e.g. the relay a call chose) leads the cold list whatever the target, unless it is
 * held down. A link that is up counts whatever the record says. Those unanswered lately go after the others, in the
 * same order among themselves, so the cap reaches the others first; when all are, the order is as without it.
 */
inline ReachSelection SelectForRole(const std::vector<ReachCandidate>& ordered, const int64_t now_ms,
                                    const std::size_t live_target, const std::size_t max_cold,
                                    const std::string& must_dial = {}) {
  ReachSelection out;
  std::vector<const ReachCandidate*> live;
  std::vector<const ReachCandidate*> rest;
  std::vector<const ReachCandidate*> live_unanswered;
  std::vector<const ReachCandidate*> rest_unanswered;
  const ReachCandidate* first = nullptr;
  for (const ReachCandidate& c : ordered) {
    if (c.peer_id.empty()) {
      continue;
    }
    if (c.connected) {
      out.connected.push_back(c.peer_id);
    } else if (ReachHeldDown(c.facts, now_ms)) {
      out.down.push_back(c.peer_id);
    } else if (!must_dial.empty() && c.peer_id == must_dial) {
      first = &c;
    } else if (c.facts.state == PeerReachState::Live) {
      (ReachUnansweredLately(c.facts, now_ms) ? live_unanswered : live).push_back(&c);
    } else {
      (ReachUnansweredLately(c.facts, now_ms) ? rest_unanswered : rest).push_back(&c);
    }
  }
  const auto latest_first = [](const ReachCandidate* a, const ReachCandidate* b) {
    return a->facts.last_ok_ms > b->facts.last_ok_ms;
  };
  std::stable_sort(live.begin(), live.end(), latest_first);
  std::stable_sort(live_unanswered.begin(), live_unanswered.end(), latest_first);
  if (first) {
    out.cold.push_back(first->peer_id);
  }
  if (out.connected.size() >= live_target) {
    return out;
  }
  for (const auto* band : {&live, &rest, &live_unanswered, &rest_unanswered}) {
    for (const ReachCandidate* c : *band) {
      if (out.cold.size() >= max_cold) {
        return out;
      }
      out.cold.push_back(c->peer_id);
    }
  }
  return out;
}

/**
 * Peers for a job the app drives (directory queries, DHT lookups): up ones first, then the
 * record's latest successes, then the rest in the app's order, those unanswered lately last — none held down — at
 * most `max`.
 */
inline std::vector<std::string> ChooseForJob(const std::vector<ReachCandidate>& ordered, const int64_t now_ms,
                                             const std::size_t max) {
  ReachSelection pick = SelectForRole(ordered, now_ms, /*live_target=*/max, /*max_cold=*/max);
  std::vector<std::string> out = std::move(pick.connected);
  for (std::string& id : pick.cold) {
    out.push_back(std::move(id));
  }
  if (out.size() > max) {
    out.resize(max);
  }
  return out;
}

/**
 * How many seeds a park needs Connected: the target, or every seed not held down when there are
 * fewer. 0 when every seed is held down — the park cannot land.
 */
inline std::size_t SeedParkNeeds(const std::size_t seeds_not_down) {
  return std::min(kRendezvousLiveTarget, seeds_not_down);
}

/**
 * A park redials a seed whose dial just missed only when that miss may pass: the record does not
 * hold it down, or it refused (up, busy for a moment). A seed that did not answer a whole dial is
 * not dialed again for the same park.
 */
inline bool SeedMissMayPass(const PeerReachFacts& facts, const int64_t now_ms) {
  return !ReachHeldDown(facts, now_ms) || facts.last_failure == PeerReachFailure::Refused;
}

} // namespace pp::mesh
