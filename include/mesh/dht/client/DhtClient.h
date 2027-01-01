#pragma once

#include "mesh/dht/DhtClocks.h"

#include "amp/link/AmpRuntime.h"
#include "amp/link/LinkEvents.h"
#include "mesh/dht/DhtRecordStore.h"
#include "mesh/dht/DhtRoutingTable.h"
#include "mesh/dht/MeshDeviceSigner.h"
#include "mesh/dht/client/DhtAskBudget.h"
#include "mesh/dht/client/DhtFollowHolds.h"
#include "mesh/dht/client/DhtHelpers.h"
#include "mesh/dht/client/DhtLookup.h"
#include "mesh/dht/DhtTypes.h"
#include "common/CodedFailure.h"
#include "common/Error.h"
#include "common/Lifetime.h"
#include "common/ValueJson.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pp::mesh {

/**
 * Client side of the Amp mesh DHT (`/pp-mesh/dht/1.0.0`): FIND_PEER as an iterative lookup
 * (`DhtLookup`, docs/DHT.md § 4.4) from the query peers and — taking part — the routing table's
 * closest, following `closer_peers` hints; a Client asks its query peers only (D2). Soft
 * reputation (misbehaviour only: malformed or wrongly signed answers), the reach record
 * (`reach_held_down` — liveness), a concurrency cap and a 60 s negative cache bound it. Taking part, it also pushes the
 * periodic signed self record. Found records land in the shared record store.
 *
 * It keeps the routing table: a peer that answers as a participant, or whose `store` the server
 * accepted, is `NoteHeard`; when its bucket is full and the bucket's oldest has been quiet a while,
 * the oldest is pinged and leaves if it does not answer (docs/DHT.md § 4.2, D5).
 *
 * Errors follow docs/ERRORS.md — wrap Amp's link failures (LinkErr) at this owning layer.
 */
class DhtClient {
public:
  enum class Err : int32_t {
    Ok = 0,
    NotStarted,
    EndpointNotRegistered,
    InvalidRequest,
    LinkFailed,
    Timeout,
    ChannelFailed,
    ProtocolError,
    ConcurrencyLimit,
    NotFound,
    /** The peer does not read our DHT version (`bad_version`; the reply names its versions): it needs an update. */
    VersionMismatch,
    /** The peer serves no DHT (`/pp-mesh/dht/1.0.0` refused at the channel open: no handler). */
    NotServed,
    Generic,
    /**
     * A helped lookup had no helper to ask: `helpers` is empty, or every one it looked at is held (`retry_after_ms`, a
     * NotServed answer) or was refused here (docs/DHT.md § 8.4). No miss: nothing is kept for the target. After
     * Generic, so the values before it keep their numbers.
     */
    NoHelpers,
    /**
     * A lookup's asks left this host and none was answered: no query peer a walk asked, no helper a helped lookup
     * asked, replied at all (docs/DHT.md § 4.4). This host's own count, never a helper's word: a reply of any kind, a
     * refusal or an error reply included (IsPeersWord), is an answer. The message is the last ask's failure. No miss,
     * as `Timeout` is not. After `NoHelpers`. Asks this host refused itself (IsLocalRefusal) or that ended here
     * (EndedHere: no address known, the not-served hold) never left: a walk all of whose asks were refused here fails
     * `ConcurrencyLimit`, a helped lookup `NoHelpers`.
     */
    NobodyAnswered,
  };

  using Failure = CodedFailure<Err>;
  using FindPeerRoe = CodedRoe<DhtFindPeerResult, Err>;
  using RpcRoe = CodedRoe<common::Object, Err>;

  struct Stats {
    uint64_t find_peer_issued = 0;
    /** DhtOpsStats::after_miss_lookups, after_miss_nothing_newer. */
    uint64_t after_miss_lookups = 0;
    uint64_t after_miss_nothing_newer = 0;
    uint64_t self_publishes = 0;
    size_t last_publish_targets = 0;
    uint64_t soft_reputation_skips = 0;
    uint64_t soft_reputation_penalized_peers = 0;
    /** DhtOpsStats::asks_refused_here. */
    uint64_t asks_refused_here = 0;
    /** Answered records skipped as "update needed" (DhtOpsStats::records_update_needed). */
    uint64_t records_update_needed = 0;
    /** Answered records skipped as made by an older build (DhtOpsStats::records_older). */
    uint64_t records_older = 0;
    /** DhtOpsStats::publish_backoff_seconds. */
    int64_t publish_backoff_seconds = 0;
    /** DhtOpsStats::publish_settle_seconds. */
    int64_t publish_settle_seconds = 0;
    /** Walks run for askers (WalkForAsker), apart from find_peer_issued. */
    uint64_t help_walks = 0;
    /** DhtOpsStats::help_dials_paced. */
    uint64_t help_dials_paced = 0;
    /** DhtOpsStats::help_walks_not_looked. */
    uint64_t help_walks_not_looked = 0;
    /** DhtOpsStats::help_asks, help_asks_refused_here. */
    uint64_t help_asks = 0;
    uint64_t help_asks_refused_here = 0;
    /** DhtOpsStats::lookup, helper_order: what is in force. */
    DhtLookupMode lookup = DhtLookupMode::QueryPeers;
    DhtHelperOrder helper_order = DhtHelperOrder::InTurn;
    /** DhtOpsStats::helped_asks, helped_lookups_out_of_time, helpers_held. */
    uint64_t helped_asks = 0;
    uint64_t helped_lookups_out_of_time = 0;
    size_t helpers_held = 0;
    /** DhtOpsStats::candidate_pings, candidates_admitted. */
    uint64_t candidate_pings = 0;
    uint64_t candidates_admitted = 0;
    /** DhtOpsStats::failed_ask_pings. */
    uint64_t failed_ask_pings = 0;
    /** DhtOpsStats::reach_marks_acted_on, reach_gone_removed, reach_held_asked_elsewhere. */
    uint64_t reach_marks_acted_on = 0;
    uint64_t reach_gone_removed = 0;
    uint64_t reach_held_asked_elsewhere = 0;
    /** DhtOpsStats::follow_asks, follow_moved, follow_dropped, follow_not_newer, follow_not_there. */
    uint64_t follow_asks = 0;
    uint64_t follow_moved = 0;
    uint64_t follow_dropped = 0;
    uint64_t follow_not_newer = 0;
    uint64_t follow_not_there = 0;
  };

  /** Map immediate link-manager failure → DHT Err (never inspect ADP/PeerLink codes). */
  static Failure WrapLinkFailure(const pp::amp::LinkFailure& child);

  /** The publish gate and our addresses are looked at no more often than this (ticks are many). */
  static constexpr int64_t kGateCheckMs = 1000;
  /** A publish nobody answered is tried again this soon (not at ttl / 2). */
  static constexpr int kPublishRetrySeconds = 10;
  /**
   * A publish every peer refused — each said it does not read our version, or serves no DHT — is not a network
   * blip that 10 s cures. It is tried again after kPublishRetrySeconds, then twice as long each time, at most
   * ttl / 2 (the regular republish); a publish someone heard resets it.
   */
  static int64_t NextPublishBackoffSeconds(int64_t previous_seconds, int ttl_seconds);
  /**
   * A heard publish whose k closest are not the last one's — the first publish always, or peers closer to our key
   * joined since — goes out again this soon, then twice as long each time while they keep changing, at most ttl / 2.
   * A record sits where the walk found the closest when it went out, and a lookup ends at the closest there are now:
   * without this, a record put out before its closest joined is not found until the ttl / 2 republish.
   */
  static constexpr int kPublishSettleFirstSeconds = 60;
  /** The wait after another change of the closest: the first, then doubling, at most ttl / 2. */
  static int64_t NextPublishSettleSeconds(int64_t previous_seconds, int ttl_seconds);
  /**
   * The seq of the host's next own record (docs/DHT.md § 4.5): the wall time in ms, or one above the last if that is
   * not above it. A record signed after a restart is above any signed before it, on a clock that did not step back.
   * Never more than five minutes ahead of `wall_ms`: past that, the wall time. At or below 0 only for a `wall_ms` at
   * or below 0; the record signed then has an `issued_at` not positive, which no store takes (expired).
   */
  static int64_t NextSelfSeq(int64_t last_seq, int64_t wall_ms);
  /** An ask that failed this way is a refusal, not silence: the peer answered that it cannot serve us. */
  static bool IsRefusal(Err code) { return code == Err::VersionMismatch || code == Err::NotServed; }
  /**
   * An ask that failed this way was answered all the same: the peer refused it (IsRefusal) or replied with what this
   * host cannot use (ProtocolError: an error reply, or one that does not read). Not NobodyAnswered (docs/DHT.md § 8.4).
   */
  static bool IsPeersWord(Err code) { return IsRefusal(code) || code == Err::ProtocolError; }
  /**
   * An ask that failed this way never left this host: its own link caps (or a yielding dial's headroom) or the help
   * pace refused it. No fact about the peer: a walk counts it not asked (DhtLookupReply::NotAsked).
   */
  static bool IsLocalRefusal(Err code) { return code == Err::ConcurrencyLimit; }
  /**
   * An ask that ended before anything left this host, with no word of the peer's in it: the client stopped, no address
   * is known for the peer (EndpointNotRegistered), or the peer's not-served hold answered for it (`NotServed` from the
   * hold, not from the peer). Neither a reply nor an ask that left: the walk and the helped lookup read it alike.
   */
  static bool EndedHere(const Failure& failure);
  /** What a `ping` learned of the peer it went to. */
  enum class PingHeard {
    /** It answered as itself and takes part. */
    Participant,
    /** It answered as itself, and does not take part (`participant` false or absent). */
    NotAParticipant,
    /** Nothing was sent: this host refused it (IsLocalRefusal) or the client stopped. No fact about the peer. */
    NotSent,
    /** No answer as itself: a failure past this host, an answer of another kind, or as another PeerId. */
    Gone,
  };
  static PingHeard PingHeardOf(const RpcRoe& answer, const std::string& peer_id);
  /** A DHT `op`:`error` reply as a failure: `bad_version` is VersionMismatch, any other code a ProtocolError. */
  static Failure FailureFromErrorReply(const common::Object& reply, const std::string& context);
  /** Query peers whose record we lack are looked up again this often. */
  static constexpr int kWarmSeconds = 15;
  /**
   * A query peer whose own record nobody has (a seed that serves the DHT without publishing itself) is asked about less
   * and less often — each ask dials the query peers — from 1 min up to 30 min; a find resets it.
   */
  static constexpr int64_t kWarmMissFirstMs = 60 * 1000;
  static constexpr int64_t kWarmMissMaxMs = 30 * 60 * 1000;
  /** The wait after another miss: the first, then doubling, at most the max. */
  static int64_t NextWarmMissDelayMs(int64_t previous_ms);
  /** How often stale buckets are looked for, a bucket's staleness, and the refresh budget (§ 4.6). */
  static constexpr int kRefreshCheckSeconds = 600;
  static constexpr int64_t kStaleBucketMs = 60 * 60 * 1000;
  static constexpr int kMaxRefreshesPerHour = 3;
  static constexpr int kSweepSeconds = 30;
  /** A held-down peer passed over is logged once a mark: again when its failures in a row change, or after this. */
  static constexpr int64_t kMarkLogAgainMs = 5 * 60 * 1000;
  /** The peers it remembers logging so: past this many, those older than kMarkLogAgainMs go (all, if none is). */
  static constexpr size_t kMarksLoggedMax = 1024;
  /**
   * Asks the host sends of its own accord to keep its table true, a minute in all (DhtAskBudget, docs/DHT.md § 4.2b):
   * an entry's peer asked for its own record when it links in. Past it, an ask is dropped, not queued.
   */
  static constexpr size_t kUpkeepAsksPerMinute = 8;
  /**
   * An entry's peer linking in is asked for its own record at most once in this long, however often it links in: its
   * first hold (DhtFollowHolds). The hold starts when the ask goes, so an ask that fails at once (the link gone before
   * its channel opened) holds the peer as long as one answered: on the safe side for the ceiling.
   */
  static constexpr int64_t kFollowAskPerPeerMs = 60 * 1000;
  /** Each answer that moved nothing doubles a peer's hold, up to this. */
  static constexpr int64_t kFollowAskHoldTopMs = 30 * 60 * 1000;
  /**
   * The peers whose holds are kept; past it, the one asked longest ago is forgotten. Under the ceiling these many asks
   * take at least kFollowAskHoldTopMs, so the one forgotten was asked at least that long ago: its hold had ended, and
   * only how far it had doubled is lost.
   */
  static constexpr size_t kFollowHeldPeers = kUpkeepAsksPerMinute * (kFollowAskHoldTopMs / DhtAskBudget::kWindowMs);
  static_assert(kFollowAskHoldTopMs % DhtAskBudget::kWindowMs == 0 && kFollowAskPerPeerMs <= kFollowAskHoldTopMs);
  /** A whole lookup stops asking after this long (the asks in flight still settle). */
  static constexpr int64_t kLookupBudgetMs = 8000;
  /** A lookup that someone answered and nobody had a record for is not repeated this soon. */
  static constexpr int64_t kNotFoundCacheMs = 60 * 1000;
  /** A full bucket's oldest heard from within this long stays without a ping. */
  static constexpr int64_t kQuietBeforePingMs = 15 * 60 * 1000;
  /**
   * A peer that answered "no DHT here" (NotServed) is not asked again for a while — no dial, every request fails
   * NotServed at once: from 1 min, doubling to 30 min, until it serves an ask or ForgetNotServed (its row changed what
   * it offers). A node does not turn the DHT on in a minute.
   */
  static constexpr int64_t kNotServedFirstMs = 60 * 1000;
  static constexpr int64_t kNotServedMaxMs = 30 * 60 * 1000;
  /** The hold after another NotServed: the first, then doubling, at most the max. */
  static int64_t NextNotServedHoldMs(int64_t previous_ms);

  /** `clocks`: wall for its self record's issue time and records' expiry; steady for its schedules (DhtClocks). */
  DhtClient(pp::amp::AmpRuntime& runtime, DhtRecordStore& store, DhtFoundRecords& found, DhtRoutingTable& table,
            DhtClocks clocks = {});

  DhtClient(const DhtClient&) = delete;
  DhtClient& operator=(const DhtClient&) = delete;

  /**
   * Takes the config. The lookup mode and the helper order in force may differ from what it asks (`Lookup`,
   * `HelperOrder`): `Walk` without `participate` stays `QueryPeers`, and `ByTarget` with a secret too short stays
   * `InTurn`, each with an error logged.
   */
  void Configure(const AmpDhtProtocolConfig& config);
  /** How FindPeer looks up now (docs/DHT.md § 8.4). */
  DhtLookupMode Lookup() const { return lookup_.load(std::memory_order_acquire); }
  /** Which helper a helped lookup asks first now. */
  DhtHelperOrder HelperOrder() const { return helpers_.Order(); }
  /**
   * The self record is signed with `sign` and carries `public_key` (ML-DSA-65), in place of the config's
   * device_signing_secret and device_signing_public, which are then not read. Each signature is checked against the key
   * before the record goes out: a signature of the wrong size or one the key does not verify publishes nothing. Set it
   * before Start.
   */
  void SetDeviceSigner(MeshDeviceSigner sign, std::vector<uint8_t> public_key);
  void Start();
  void Stop();
  bool IsStarted() const { return started_.load(std::memory_order_acquire); }

  /**
   * Taking part: publish the self record when due (ttl / 2) or when our addresses changed, if the
   * gate is open (a dialable ADP address, `may_publish`) — at the k closest to our key that answer
   * a walk to it, and at the query peers (docs/DHT.md § 4.5).
   */
  void PublishSelfIfDue();
  /** Taking part: walk into buckets nobody was heard from for an hour, a few an hour (§ 4.6). */
  void RefreshIfDue();
  /**
   * Taking part: ping the candidates the table hands out (DhtRoutingTable::TakeCandidateToPing, its pace); a pong as
   * itself that says it takes part admits one (docs/DHT.md § 4.2a).
   */
  void PingCandidatesIfDue();
  /** `SweepHeldDown` every kSweepSeconds. */
  void SweepIfDue();
  /** Contacts the reach record says are gone (`reach_gone`) and not linked leave the routing table (D5). */
  void SweepHeldDown();
  /**
   * The record for `target_peer_id`: held, else looked up as `Lookup()` says (docs/DHT.md § 4.4, § 8.4). `on_done`
   * once. Called on the io lane (AmpDhtProtocol::FindPeer posts it there); a helped lookup started off it posts its
   * first ask there. A helped lookup asks the helpers one at a time on the io lane, and ends by kHelpedLookupBudgetMs.
   */
  void FindPeer(const std::string& target_peer_id, std::function<void(FindPeerRoe)> on_done);
  /**
   * A lookup after a dial to what this host holds for `target_peer_id` failed (docs/DHT.md § 4.4): the held record
   * does not answer it. It looks up as `Lookup()` says, a record no newer than the held one counting as none found, and
   * answers a newer one, else the held one with `nothing_newer`. One a target runs per kNotFoundCacheMs; inside that,
   * the held one with `nothing_newer` at once. With nothing held, as FindPeer. As FindPeer for threads and `on_done`.
   */
  void FindPeerAfterMiss(const std::string& target_peer_id, std::function<void(FindPeerRoe)> on_done);
  /**
   * The live record this host holds for `peer_id`, STOREd here (or its own) or found by its own lookups (docs/DHT.md
   * § 8.6): the higher seq when both hold one, the stored one on a tie.
   */
  std::optional<PeerRoutingRecord> Held(const std::string& peer_id) const;
  /** The record Held for `peer_id` names `address` among its multiaddrs (the same address, as HoldsAt compares). */
  bool HeldNames(const std::string& peer_id, const std::string& address) const;
  /**
   * Every way `record` names to its subject is held down here (DhtRecordNoWayHere; a relay of its relays entry held
   * down at all): it does not end the host's own walk, and after a miss it is not dialled again with no walk
   * (docs/DHT.md § 4.4). Never with the reach record unwired.
   */
  bool NoWayHere(const PeerRoutingRecord& record) const;
  /**
   * As above, with a second source: a way is also no way when the reach that just missed tried it here (`tried`, the
   * same address as HoldsAt compares; a relay it had). The subject needs no hold then: the reach missed it.
   */
  bool NoWayHere(const PeerRoutingRecord& record, const DhtTriedHere& tried) const;
  /** What a walk for `asker` already found for `target_peer_id` or missed (docs/DHT.md § 8.6): that asker's only. */
  struct HelpHeld {
    /** Empty: a miss still in this asker's negative cache. */
    std::optional<PeerRoutingRecord> record;
  };
  std::optional<HelpHeld> HeldForAsker(const std::string& asker, const std::string& target_peer_id);
  /** How a walk for an asker ended. */
  struct HelpWalked {
    std::optional<PeerRoutingRecord> record;
    /** Found, or someone answered and nobody had it. False: nobody could be asked or nobody answered. */
    bool walked = false;
  };
  /**
   * Taking part: one walk toward `target_peer_id` for `asker` (docs/DHT.md § 8.2), asking for `budget` (the asks in
   * flight then still settle), its asks without `walk`. Not held to max_concurrent_lookups: the server's help limits
   * bound these. Its answers never touch the routing table (no admission, no address, no liveness), and a bad answer
   * still counts against its server. What it finds or misses is kept for `asker` only; a walk nobody answered keeps
   * nothing. `done` exactly once.
   */
  void WalkForAsker(const std::string& asker, const std::string& target_peer_id, std::chrono::milliseconds budget,
                    std::function<void(HelpWalked)> done);
  /**
   * A DHT participant was heard from over an authenticated exchange on `link` (the one its answer or its store came
   * over): admit or refresh it, counted under the link's network (`NetworkOfLink`) and dialled at an address on the
   * link's IP (`AddressOnLink`: the link's own endpoint, else its own signed `record`'s there), as
   * DhtRoutingTable::NoteHeard says. A full bucket's oldest, quiet long enough, is pinged (§ 4.2). What the table did;
   * `Rejected` when the link is gone or is not `peer_id`'s. Every way into the table goes through it.
   */
  DhtRoutingTable::Heard NoteHeard(const std::string& peer_id, pp::amp::LinkHandle link,
                                   const std::optional<PeerRoutingRecord>& record);
  /**
   * The address-only form, until the next major: it admits or refreshes `peer_id` at `dial_addr`, an address the caller
   * states, and counts it under that address's network (DhtRoutingTable's address-only NoteHeard). The mesh calls the
   * overload above, which takes both from the link the peer was heard on. `Rejected` when either is empty.
   */
  DhtRoutingTable::Heard NoteHeard(const std::string& peer_id, const std::string& dial_addr);
  /**
   * A link event, on the io lane (AmpDhtProtocol passes every one on). Taking part: a link in from a routing-table
   * entry or a replacement, from another address than the entry's, asks the peer at once, over that link, for its own
   * record; one not older than this host holds moves the entry to its address on the link's IP (docs/DHT.md § 4.2b).
   * At most one ask a
   * peer in its hold (kFollowAskPerPeerMs, doubled by each answer that moved nothing up to kFollowAskHoldTopMs), and
   * kUpkeepAsksPerMinute in all.
   */
  void OnLinkEvent(const pp::amp::LinkEvent& event);
  /** The peer's row changed what it offers: a NotServed hold on it ends now. */
  void ForgetNotServed(const std::string& peer_id);
  /** Held after a NotServed answer: asked nothing until the hold ends. */
  bool NotServedHeld(const std::string& peer_id) const;

  Stats OutboundStats() const;

private:
  struct WalkOutcome : DhtLookup::Outcome {
    /** The last ask's failure (meaningful when nobody answered). */
    Failure last_failure = Failure::Of(Err::NotFound, "find_peer not found");
    /** Asks that failed as refusals (`IsRefusal`): the peer cannot serve us, it did not just stay silent. */
    size_t refused = 0;
    /**
     * Asks that failed with the peer's word (`IsPeersWord`), given to this ask: replied, though not with an answer the
     * walk could use. One that ended here (EndedHere) is not counted.
     */
    size_t said = 0;
    /** Asks that ended before anything left this host (EndedHere): of `asked`, beside `not_asked`. */
    size_t ended_here = 0;
  };
  /**
   * A `DhtLookup` toward `target_peer_id` from the query peers and the table (no cache, no cap), asking for `budget`.
   * `walked_for`: the host (kSelf), whose walks teach the table, or an asker, whose never do.
   */
  void Walk(const std::string& target_peer_id, DhtLookup::Limits limits, std::function<void(WalkOutcome)> done,
            const std::string& walked_for = DhtFoundRecords::kSelf,
            std::chrono::milliseconds budget = std::chrono::milliseconds(kLookupBudgetMs), bool wide = true);
  /** FindPeer in `mode`: a query peer's warm-up walks in any mode (§ 8.4), the rest as `Lookup()` says. */
  void FindPeerIn(DhtLookupMode mode, const std::string& target_peer_id, std::function<void(FindPeerRoe)> on_done,
                  std::optional<int64_t> seq_floor = std::nullopt);
  /** A `Helped` lookup (docs/DHT.md § 8.4); its state is on the io lane. */
  struct HelpedLookup;
  void FindPeerHelped(const std::string& target_peer_id, std::function<void(FindPeerRoe)> on_done,
                      std::optional<int64_t> seq_floor);
  void AskNextHelper(const std::shared_ptr<HelpedLookup>& lookup);
  void AskHelper(const std::shared_ptr<HelpedLookup>& lookup, const std::string& helper);
  void OnHelperAnswer(const std::shared_ptr<HelpedLookup>& lookup, const std::string& helper, RpcRoe answer);
  void FinishHelped(const std::shared_ptr<HelpedLookup>& lookup, FindPeerRoe result);
  static std::string AskerMissKey(const std::string& asker, const std::string& target_peer_id);
  std::vector<std::string> PublishableAddrs() const;
  void WarmQueryPeersIfDue(int64_t now_steady_ms);
  /** A warm-up lookup of `peer_key` answered: found clears its backoff, a miss doubles it. */
  void NoteWarmResult(const std::string& peer_key, bool found);
  /** A configured query peer, by its dial key or the PeerId an alias key's link proved: never held down. */
  bool IsQueryPeer(const std::string& peer_id) const;
  /** `reach_held_down` says so, no link is up, and it is no query peer: not dialled where its mark holds it. */
  bool HeldDown(const std::string& peer_id) const;
  /** The mark on a peer HeldDown names (`reach_mark`; none known when unset); nullopt when it is not held down. */
  std::optional<DhtReachMark> MarkOf(const std::string& peer_id) const;
  /** `mark` holds its peer at `address`: one of the addresses it failed at, or any when those are not known. */
  static bool HoldsAt(const DhtReachMark& mark, const std::string& address);
  /** HeldDown, and held at `address` (HoldsAt). */
  bool HeldDownAt(const std::string& peer_id, const std::string& address) const;
  /** `reach_gone` (else `reach_held_down`) says so and no link is up: it leaves the table. */
  bool Gone(const std::string& peer_id) const;
  /**
   * Log and count acting on a peer's mark at `address` (docs/DHT.md § 4.2): `gone` (removed) each time, `held_down`
   * (passed over) once a mark (kMarkLogAgainMs).
   */
  void NoteMarkActedOn(const std::string& peer_id, const std::string& address, bool gone);
  /** Remove a gone contact from the table, logged and counted. */
  void RemoveGone(const DhtContact& contact);
  struct RpcOptions {
    /** Yielding for a helped walk's ask (its dial and channel give way to the host's own; Amp's LinkWork). */
    pp::amp::LinkWork work = pp::amp::LinkWork::Own;
    /** The wait for the answer, which the channel's read timeout follows; unset: `find_peer_timeout_ms`. */
    std::optional<std::chrono::milliseconds> timeout;
    /** The channel holds its link warm until the ask ends (a helped lookup's ask, docs/DHT.md § 8.4). */
    bool hold_link = false;
    /**
     * Set: Rpc puts here a call that lets the ask go now (its channel closed, a request not sent yet never sent),
     * answering `Timeout` unless it was answered first. Io lane.
     */
    std::shared_ptr<std::function<void()>> let_go;
    /**
     * Set: asked on this one link only, never dialled: the ask fails at once when the link is gone (an entry's peer
     * asked when it links in, docs/DHT.md § 4.2b).
     */
    std::optional<pp::amp::LinkHandle> on_link;
    /**
     * Set: Rpc puts here the link the ask's channel went on, before the answer (left invalid when the open went by the
     * key, with no link up to name). The answer came over that link alone. Io lane.
     */
    std::shared_ptr<pp::amp::LinkHandle> link_out;
  };
  void Rpc(const std::string& peer_key, common::Object request, std::function<void(RpcRoe)> on_response,
           RpcOptions options);
  /**
   * The records a `find_peer_result` from `peer_key` carries for `target_peer_id`, each checked as § 4.4 says:
   * the best one, its subject's own if it answered (`self_answer`). `saw_bad`: one was malformed or wrongly signed.
   */
  DhtLookupAnswer ReadRecords(const std::string& peer_key, const common::Object& response,
                              const std::string& target_peer_id, bool& saw_bad,
                              std::optional<PeerRoutingRecord>& self_answer);
  void NoteSoftReputationBad(const std::string& peer_key);
  bool SoftReputationAllows(const std::string& peer_key) const;
  std::vector<std::string> FilteredQueryPeerKeys();
  /** One `find_peer` to `candidate` within a lookup; the answer's records already checked. */
  /** `note_table`: a participant's answer admits or refreshes it (the host's own walks only). */
  void AskForPeer(const DhtLookupCandidate& candidate, const std::string& target_peer_id, bool note_table,
                  std::function<void(CodedRoe<DhtLookupAnswer, Err>)> done);
  /**
   * Ping a full bucket's oldest: it stays if it answers, and if this host did not send the ping (a local refusal, or
   * nowhere to send it: no address in the dial book and no link up); else it leaves for a replacement. It registers
   * nothing in the dial book.
   */
  void PingContact(const DhtContact& contact);
  /**
   * The end of a walk of this host's own that someone answered: each table entry whose every ask in it failed
   * (DhtLookup::Outcome::failed) gets one ping (PingContact), at most DhtRoutingTable::kFailedAskPingsPerMinute a
   * minute; one that does not answer leaves (docs/DHT.md § 4.2).
   */
  void PingFailedAsks(const std::vector<std::string>& failed);
  /**
   * Ask `peer_id`, an entry (or a replacement) that linked in on `link`, for its own record: one not older than held
   * moves the entry to its address on the link's IP (docs/DHT.md § 4.2b). Its answer sets the peer's hold.
   */
  void AskToFollow(const std::string& peer_id, pp::amp::LinkHandle link);
  /** AskToFollow's answer, which came over `link`, taken: true when it moved the entry. */
  bool TakeFollowAnswer(const std::string& peer_id, pp::amp::LinkHandle link, const common::Object& response);
  /** The `closer_peers` a server answered the host's own walk with: candidates, while taking part (§ 4.2a). */
  void NoteCandidates(const std::string& peer_key, const std::vector<DhtCloserPeer>& closer);
  /** One candidate's ping (TakeCandidateToPing's). */
  void PingCandidate(const DhtCandidate& candidate);
  /**
   * The peer that answered on `link` took part: NoteHeard over that link, with its own record (`its_record`, its self
   * answer, else the one held).
   */
  void NoteAnswered(const common::Object& response, const std::optional<PeerRoutingRecord>& its_record,
                    pp::amp::LinkHandle link);
  /** What NoteHeard does after the table took it: a full bucket's quiet oldest is pinged. */
  DhtRoutingTable::Heard AfterHeard(const DhtRoutingTable::HeardResult& heard, int64_t now_ms);

  pp::amp::AmpRuntime& runtime_;
  DhtRecordStore& store_;
  /** What this host's own lookups found (DhtFoundRecords::kSelf): never served to others. */
  DhtFoundRecords& found_;
  DhtRoutingTable& table_;
  AmpDhtProtocolConfig config_;
  MeshDeviceSigner device_signer_;
  std::vector<uint8_t> device_public_;
  std::atomic<bool> started_{false};
  /** The last self record's seq (NextSelfSeq): touched only in PublishSelfIfDue, as its schedule below is. */
  int64_t self_seq_ = 0;
  DhtClocks clocks_;
  // Its schedule, in steady ms.
  int64_t next_self_publish_ms_ = 0;
  int64_t next_gate_check_ms_ = 0;
  std::vector<std::string> published_addrs_;
  std::vector<std::string> published_relays_;
  std::atomic<bool> publishing_{false};
  std::atomic<bool> retry_publish_{false};
  /** How soon a `retry_publish_` publish goes: kPublishRetrySeconds, or the refused backoff. */
  std::atomic<int64_t> publish_retry_seconds_{kPublishRetrySeconds};
  /** The refused backoff now (0: the last publish was heard, or failed otherwise). */
  std::atomic<int64_t> publish_backoff_seconds_{0};
  /**
   * The last heard publish's closest, sorted; touched only in its walk's callback, while `publishing_` is held.
   * The settle wait now (kPublishSettleFirstSeconds): 0 once a publish found the same closest as the one before.
   */
  std::vector<std::string> published_closest_;
  std::atomic<int64_t> publish_settle_seconds_{0};
  int64_t next_warm_ms_ = 0;
  int64_t next_refresh_check_ms_ = 0;
  int64_t refresh_window_end_ms_ = 0;
  int refreshes_in_window_ = 0;
  int64_t next_sweep_ms_ = 0;

  mutable std::mutex stats_mutex_;
  uint64_t find_peer_issued_ = 0;
  uint64_t after_miss_lookups_ = 0;
  uint64_t after_miss_nothing_newer_ = 0;
  uint64_t soft_reputation_skips_ = 0;
  uint64_t self_publishes_ = 0;
  size_t last_publish_targets_ = 0;
  uint64_t records_update_needed_ = 0;
  uint64_t records_older_ = 0;
  uint64_t help_walks_ = 0;
  uint64_t help_dials_paced_ = 0;
  uint64_t asks_refused_here_ = 0;
  uint64_t help_walks_not_looked_ = 0;
  uint64_t help_asks_ = 0;
  uint64_t help_asks_refused_here_ = 0;
  uint64_t helped_asks_ = 0;
  uint64_t helped_lookups_out_of_time_ = 0;

  /** The lookup mode in force (Configure). */
  std::atomic<DhtLookupMode> lookup_{DhtLookupMode::QueryPeers};
  /** The helpers' order, shifts and holds (docs/DHT.md § 8.4). */
  mutable DhtHelpers helpers_;

  /** A helped walk's dial to `network` may start now: under kHelpDialsPerNetworkPerMinute, and counted if so. */
  bool TakeHelpDial(const std::string& network);
  std::mutex help_dials_mutex_;
  /** Helped walks' dials in the last minute, by network: a network with none left is dropped. */
  std::unordered_map<std::string, std::deque<int64_t>> help_dials_;

  mutable std::mutex reputation_mutex_;
  struct SoftRep {
    int bad_count = 0;
    int64_t cooldown_until_ms = 0; // steady
  };
  std::unordered_map<std::string, SoftRep> soft_reputation_;

  void NoteNotServed(const std::string& peer_id);
  void NoteServed(const std::string& peer_id);
  mutable std::mutex not_served_mutex_;
  struct NotServedHold {
    int64_t hold_ms = 0;
    int64_t until_ms = 0;
  };
  std::unordered_map<std::string, NotServedHold> not_served_;

  std::atomic<int> inflight_lookups_{0};

  std::mutex not_found_mutex_;
  std::unordered_map<std::string, int64_t> not_found_until_ms_;
  /** Misses walked for askers, by AskerMissKey: each answers only the asker it was walked for (§ 8.6). */
  std::unordered_map<std::string, int64_t> asker_not_found_until_ms_;
  /** Targets a lookup after a miss ran for, until when another waits (kNotFoundCacheMs; under not_found_mutex_). */
  std::unordered_map<std::string, int64_t> after_miss_until_ms_;

  struct WarmMiss {
    int64_t next_ms = 0;
    int64_t delay_ms = 0;
  };
  std::mutex warm_mutex_;
  std::unordered_map<std::string, WarmMiss> warm_misses_;

  std::mutex ping_mutex_;
  std::unordered_set<std::string> pinging_;
  /** Which candidate is pinged: the io lane's (Tick). */
  std::mt19937_64 candidate_random_{std::random_device{}()};
  uint64_t candidate_pings_ = 0;            // stats_mutex_
  uint64_t candidates_admitted_ = 0;        // stats_mutex_
  uint64_t failed_ask_pings_ = 0;           // stats_mutex_
  uint64_t reach_marks_acted_on_ = 0;       // stats_mutex_
  uint64_t reach_gone_removed_ = 0;         // stats_mutex_
  uint64_t reach_held_asked_elsewhere_ = 0; // stats_mutex_
  /** Held-down peers passed over and logged: the mark's failures in a row, and when (NoteMarkActedOn). */
  struct MarkLogged {
    int fails_in_row = 0;
    int64_t at_ms = 0;
  };
  std::mutex mark_log_mutex_;
  std::unordered_map<std::string, MarkLogged> marks_logged_;

  /** The host's own asks for its table's upkeep: kUpkeepAsksPerMinute in all (§ 4.2b). */
  DhtAskBudget upkeep_asks_{kUpkeepAsksPerMinute};
  uint64_t follow_asks_ = 0;      // stats_mutex_
  uint64_t follow_moved_ = 0;     // stats_mutex_
  uint64_t follow_dropped_ = 0;   // stats_mutex_
  uint64_t follow_not_newer_ = 0; // stats_mutex_
  uint64_t follow_not_there_ = 0; // stats_mutex_
  /** How long each entry's peer is held after it was asked for its own record (OnLinkEvent). */
  DhtFollowHolds follow_holds_{kFollowAskPerPeerMs, kFollowAskHoldTopMs, kFollowHeldPeers};

  /** Timers a helped lookup posts: no-ops once this client is gone. Last, so it goes first. */
  pp::Lifetime timers_;
};

} // namespace pp::mesh
