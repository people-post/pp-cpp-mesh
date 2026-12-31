#pragma once

#include "mesh/reach/PeerReachCoordinator.h"

#include "amp/link/LinkEvents.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace pp::mesh {

/** What the record says about a peer (docs/PEER_REACH.md § 4). */
enum class PeerReachState : uint8_t {
  /** No outcome yet on this network. */
  Unknown,
  Live,
  /** It could not be reached; not dialed for a job before `retry_at_ms`. */
  Down,
};

/** Why a peer went Down. */
enum class PeerReachFailure : uint8_t {
  None,
  /** A dial got no answer (every candidate timed out). */
  NoAnswer,
  /**
   * An address proved for it answered, not on versions (a Close, a handshake message that failed, another identity):
   * something is there — short retry.
   */
  Refused,
  /** A kept-alive link to it went silent (its echoes unanswered). */
  KeepaliveLost,
  /** The OS has no route to it. */
  Unreachable,
  /**
   * An address proved for it named versions we do not speak (a version reply, a Close naming its MSH versions): no
   * dial works until one side changes.
   */
  VersionMismatch,
};

const char* PeerReachStateName(PeerReachState state);
const char* PeerReachFailureName(PeerReachFailure failure);

struct PeerReachFacts {
  PeerReachState state = PeerReachState::Unknown;
  int64_t last_ok_ms = 0;
  PeerLinkKind last_ok_path = PeerLinkKind::Unknown;
  int64_t last_fail_ms = 0;
  PeerReachFailure last_failure = PeerReachFailure::None;
  int64_t down_since_ms = 0;
  int64_t retry_at_ms = 0;
  int fails_in_row = 0;
  /**
   * Where the last failure taken was: the address of a proved answer (LinkEvent::proved_answer); else a failed dial's
   * proved addresses tried, in order (LinkEvent::proved_addresses_tried); a lost link's address when this host had
   * dialled it; empty when not known.
   */
  std::vector<std::string> failed_at;
  /**
   * When (the record's clock, ms) a dial at a proved address last went unanswered while nobody outside was heard
   * (failures_not_taken_nobody_heard; a dial that tried only unproven addresses, or a carried one, never sets it); 0
   * when none. A fact for ordering, never a verdict: it sets no state and no retry time, and the peer is still dialled.
   * Any Connected clears it; it belongs to the network it was set on (after a local network change it reads 0).
   */
  int64_t unanswered_at_ms = 0;
  /**
   * The proved addresses the last failed dial tried (LinkEvent::proved_addresses_tried), whether the failure was taken
   * (silence, a proved answer) or not taken because nobody outside was heard (not carried, not yielding), and when (the
   * record's clock, ms; 0 when none). What a dial here just failed at, for the lookup after a miss (docs/DHT.md § 4.4):
   * it does not judge the peer, and the down-judgement reads nothing from it. Any Connected clears it; it belongs to
   * the network it was set on (after a local network change it reads empty).
   */
  std::vector<std::string> dial_failed_at;
  int64_t dial_failed_at_ms = 0;
  /**
   * An address a dial of this host's went to, and when that attempt failed (the record's clock, ms): the dial's last
   * attempt, told after its DialFailed, failed when the dial did.
   */
  struct Tried {
    std::string address;
    int64_t at_ms = 0;
  };
  /**
   * Every address this host's own dials of the peer went to and failed at since it was last reached, proved for it or
   * not (each failed attempt's Dropped: outbound, direct, not yielding, not ended by this side; a dial's last attempt
   * by its DialFailed's handle, an earlier one under a dial key that is a PeerId), the last kMaxTried, each with its
   * latest failure. A fact about this host's own dials for the lookup after a miss (docs/DHT.md § 4.4): it does not
   * judge the peer, and the down-judgement reads nothing from it. Any Connected clears it; it belongs to the network it
   * was set on (after a local network change it reads empty).
   */
  std::vector<Tried> dial_tried;
};

/** Failures the record was told of, and why some were not taken (docs/PEER_REACH.md § 4). */
struct PeerReachRecordStats {
  /** Failures taken (a dial that failed, a link lost): each marked its peer Down. */
  uint64_t failures_taken = 0;
  /** Of failures_taken: a failed dial a proved address answered (LinkEvent::proved_answer). */
  uint64_t failures_taken_answers = 0;
  /** A failed dial that tried no address proved for the peer (only another peer's word named them). */
  uint64_t failures_not_taken_unproven = 0;
  /**
   * A failure by silence or an error of this host's (no answer from a proved address) while it heard nobody outside
   * its own networks (its own network may be what failed).
   */
  uint64_t failures_not_taken_nobody_heard = 0;
  /** A carried link's loss (the carrier, or its link, may be what went). */
  uint64_t failures_not_taken_carried = 0;
};

/**
 * Facts the mesh observes about reaching each peer — fed by Amp's link events (Connected,
 * DialFailed, a kept-alive link going silent), nothing a peer reports. One record per mesh
 * (MeshConnectivity), bounded (oldest dropped past kMaxPeers), in memory. A Down mark belongs to
 * the network it was made on: after a local network change it reads Unknown. A failure is taken
 * only when it says something about the peer: a dial that an address proved for it answered
 * (LinkEvent::proved_answer), or that tried a proved address and failed while this host heard someone
 * outside its own networks; a lost link that was not carried, when someone outside was heard after
 * the link last heard its peer (docs/PEER_REACH.md § 4.2a). Thread-safe.
 */
class PeerReachRecord {
public:
  /** The clock the record's times are on (steady, ms); callers pass it as `now_ms`. */
  static int64_t NowMs();

  static constexpr size_t kMaxPeers = 512;
  static constexpr int64_t kRetryFirstMs = 5 * 60 * 1000;
  static constexpr int64_t kRetryMaxMs = 30 * 60 * 1000;
  static constexpr int64_t kRetryRefusedMs = 60 * 1000;
  /** PeerReachFacts::dial_tried keeps this many addresses, the latest, for this many peers (the oldest go). */
  static constexpr size_t kMaxTried = 8;
  static constexpr size_t kMaxTriedPeers = 128;
  /**
   * A failed dial's last attempt is told after its DialFailed (Amp drops the attempt's link at its next turn): the
   * dial closes then (DialClosing). One not closed this long after its DialFailed is not waited for.
   */
  static constexpr int64_t kDialCloseWaitMs = 1000;

  void NoteConnected(const std::string& peer_id, PeerLinkKind path, int64_t now_ms);
  void NoteFailed(const std::string& peer_id, PeerReachFailure failure, int64_t now_ms, uint64_t network_gen,
                  std::vector<std::string> failed_at = {});
  /**
   * Apply an Amp link event (posted on the mesh io lane). Returns the peer whose failed dial this event closed (its
   * last attempt, told: the Dropped of its DialFailed's own link, by that handle alone), whatever the attempt's dial
   * key or the identity that answered it; none otherwise.
   */
  std::optional<std::string> OnLinkEvent(const pp::amp::LinkEvent& event, int64_t now_ms, uint64_t network_gen);

  /** As of `network_gen`: a Down mark from an earlier network reads Unknown, an unanswered_at_ms from one 0. */
  PeerReachFacts Facts(const std::string& peer_id, uint64_t network_gen) const;
  /** Not Down, or Down past its retry time. */
  bool MayDial(const std::string& peer_id, int64_t now_ms, uint64_t network_gen) const;
  /**
   * A dial of the peer failed (DialFailed, not yielding, not a dual dial's loser) and its last attempt's Dropped has
   * not come yet, less than kDialCloseWaitMs ago: `dial_tried` may still lack the address that attempt went to.
   */
  bool DialClosing(const std::string& peer_id, int64_t now_ms) const;
  size_t Size() const;
  PeerReachRecordStats Stats() const;

private:
  struct Entry {
    PeerReachFacts facts;
    uint64_t down_network_gen = 0;
    uint64_t unanswered_network_gen = 0;
    uint64_t dial_failed_network_gen = 0;
    int64_t touched_ms = 0;
  };
  /**
   * What this host's own dials of a peer tried (PeerReachFacts::dial_tried), kept apart from the entries: a dial that
   * says nothing of its peer touches no entry (Size), and these never push one out.
   */
  struct TriedEntry {
    std::vector<PeerReachFacts::Tried> list;
    uint64_t network_gen = 0;
    /** DialClosing: the failed dial's last attempt (DialFailed's handle), and when it failed; none when closed. */
    std::optional<pp::amp::LinkHandle> closing;
    int64_t closing_since_ms = 0;
    int64_t touched_ms = 0;
  };

  /** Why a failure event is not taken; None when it says something of its peer. */
  enum class NotTaken : uint8_t { None, Unproven, Carried, NobodyHeard };

  Entry& Touch(const std::string& peer_id, int64_t now_ms);
  TriedEntry& TouchTried(const std::string& peer_id, int64_t now_ms);
  /** NoteFailed; `answer`: the failure is a proved address's answer (counted in failures_taken_answers). */
  void Take(const std::string& peer_id, PeerReachFailure failure, int64_t now_ms, uint64_t network_gen,
            std::vector<std::string> failed_at, bool answer);
  /** A failed dial at a proved address, not carried, not taken because nobody outside was heard. */
  void NoteUnanswered(const std::string& peer_id, int64_t now_ms, uint64_t network_gen);
  /** A failed dial's proved addresses, taken or not taken because nobody outside was heard (`dial_failed_at`). */
  void NoteDialFailedAt(const std::string& peer_id, std::vector<std::string> tried, int64_t now_ms,
                        uint64_t network_gen);
  /** A failed attempt of a dial of this host's; the peer whose dial it closed when it is the dial's last. */
  std::optional<std::string> NoteAttemptFailed(const pp::amp::LinkEvent& event, int64_t now_ms, uint64_t network_gen);
  /** Whether a failure event says anything of its peer (None); counts the reason when not. */
  NotTaken Says(const pp::amp::LinkEvent& event);
  static PeerReachFacts AsOf(const Entry& entry, uint64_t network_gen);

  mutable std::mutex mu_;
  std::unordered_map<std::string, Entry> entries_;
  std::unordered_map<std::string, TriedEntry> tried_;
  PeerReachRecordStats stats_;
};

} // namespace pp::mesh
