#pragma once

#include "mesh/types/MeshConfigTypes.h"

#include "common/ExtArea.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>
namespace pp::mesh {

inline constexpr const char* kDhtProtocolId = "/pp-mesh/dht/1.0.0";
inline constexpr int kDhtWireVersion = 1;
/**
 * The `version` a `PeerRoutingRecord` carries, outside (JSON `version`, read first) and inside (the byte after the
 * domain in its signed bytes): 2 since the release-1 cutover (docs/DHT.md § 4.5b), the floor, and what a record with
 * an address carries. A newer one is "update needed", an older one (or none) "made by an older build"; neither is
 * ever counted as misbehaviour (`PeerRoutingRecordSupportOf`). The DHT wire's own `version` stays 1.
 */
inline constexpr int kPeerRoutingRecordVersion = 2;
/**
 * A record with no address, naming its relays (docs/DHT.md § 8.5): v2's form, `multiaddrs` empty, at least one relay
 * named. Only such a record is version 3: one labelled 3 that carries addresses is a form this build does not read
 * (update needed). The version a record carries follows from its form (`PeerRoutingRecordVersionOf`).
 */
inline constexpr int kPeerRoutingRecordRelaysOnlyVersion = 3;

/** Relay caps in DHT records (n2-caps); same vocabulary as directory mesh_node. */
struct PeerRoutingCapabilities {
  bool circuit_relay = false;
  bool media_relay = false;
};

struct PeerRoutingRecord {
  std::string peer_id;
  /** Orders one subject's records, the higher the newer (docs/DHT.md § 4.5b); no reader takes a time from it. */
  int64_t seq = 0;
  int64_t ttl_seconds = 3600;
  int64_t issued_at = 0;
  std::vector<std::string> multiaddrs;
  std::optional<PeerRoutingCapabilities> capabilities;
  /**
   * The signed extension area (pp-cpp-common's ExtArea), the last field of the signed bytes; JSON `ext_b64`. One entry
   * type is defined, the relays a host is parked on (`kPeerRoutingExtRelays`, 0x0009, not critical). Unknown
   * non-critical entries are kept, so a stored or forwarded record still verifies; an unknown critical one makes the
   * record "update needed" once it verifies.
   */
  pp::ExtArea ext;
  /**
   * The signature as a typed blob (base64): its first byte is the algorithm id (pp-cpp-crypto `AlgId`, signature kind;
   * 1 = ml-dsa-65), so the algorithm needs no field of its own. It verifies only with a key of the same id.
   */
  std::string signature_b64;
  /**
   * The signer's public key as a typed blob (base64; ml-dsa-65: id 1, then the 1952-byte key): with it any node can
   * check the record — the raw key derives `peer_id`, and the signature holds. Not part of the signed bytes (the
   * PeerId binds it). `PeerRoutingPublicKeyB64` makes one from a raw key.
   */
  std::string public_key_b64;
};

/**
 * A `find_peer_result.closer_peers` entry (docs/DHT.md § 4.3): a DHT participant near the target
 * key, from the responder's routing table — a hint to ask, never a table entry by itself.
 */
struct DhtCloserPeer {
  std::string peer_id;
  /** Ends in `/p2p/<peer_id>`, so dialling it authenticates the peer. */
  std::string multiaddr;
};

/**
 * How many `closer_peers` a responder offers (the contract's `k_closer`): k, as in Kademlia — a
 * walk to the k closest (publishing) only meets them all if each answer can name that many.
 */
inline constexpr size_t kDhtCloserPeers = 20;

struct DhtFindPeerResult {
  std::string peer_id;
  PeerRoutingRecord record;
  bool from_cache = false;
  /**
   * A lookup after a miss (`FindPeerAfterMiss`) found nothing newer than the record it held: `record` is that one, the
   * one a dial already failed at (docs/DHT.md § 4.4).
   */
  bool nothing_newer = false;
  /**
   * The helper whose answer carried the record, as `AmpDhtProtocolConfig::helpers` names it (docs/DHT.md § 8.4); empty
   * when the record was held or not found through a helper.
   */
  std::string helper;
};

/** How `FindPeer` looks up a record it does not hold (docs/DHT.md § 8.4). */
enum class DhtLookupMode {
  /** Its query peers only, no hints followed: a host that does not take part (§ 4.4). */
  QueryPeers,
  /** Only `helpers`, one at a time, asking each to walk (`walk`). */
  Helped,
  /** The query peers and the table's closest, hints followed (§ 4.4): needs `participate`. */
  Walk,
};

/** Which helper a helped lookup asks first (docs/DHT.md § 8.4). */
enum class DhtHelperOrder {
  /** Each lookup starts at the next helper in turn. */
  InTurn,
  /** Each target has its own order of the helpers, ranked under `helper_order_secret`. */
  ByTarget,
};

/** The status's names: "query_peers", "helped", "walk"; "in_turn", "by_target". */
inline const char* DhtLookupModeName(const DhtLookupMode mode) {
  switch (mode) {
    case DhtLookupMode::QueryPeers:
      return "query_peers";
    case DhtLookupMode::Helped:
      return "helped";
    case DhtLookupMode::Walk:
      return "walk";
  }
  return "query_peers";
}
inline const char* DhtHelperOrderName(const DhtHelperOrder order) {
  return order == DhtHelperOrder::ByTarget ? "by_target" : "in_turn";
}

/** Ops snapshot for an operator's status or an app's network debug view. */
struct DhtOpsStats {
  bool started = false;
  bool participate = false;
  /**
   * Records held: those in the store (STOREd here by their subjects, and the host's own) and `found_records`. A PeerId
   * the host holds in both counts once, as the status's `records` lists it.
   */
  size_t cached_records = 0;
  /** The records lookups found, kept for whom they were found and served to nobody else (DHT.md § 8.6). */
  size_t found_records = 0;
  /** Routing-table contacts (docs/DHT.md § 4.2). */
  size_t routing_contacts = 0;
  /**
   * Peers hints named, waiting to be pinged into the routing table (DHT.md § 4.2a); pings sent that ended (answered
   * or not; one this host's caps refused is not counted); admitted by one.
   */
  size_t routing_candidates = 0;
  uint64_t candidate_pings = 0;
  uint64_t candidates_admitted = 0;
  /** Table entries pinged because every ask of a walk of the host's own to them failed (DHT.md § 4.2). */
  uint64_t failed_ask_pings = 0;
  uint64_t inbound_find_peer = 0;
  uint64_t inbound_store = 0;
  uint64_t inbound_rate_limited = 0;
  uint64_t store_rejected = 0;
  uint64_t find_peer_issued = 0;
  /**
   * Lookups after a miss (DHT.md § 4.4), past what was held; of those, answered `nothing_newer` (a walk found nothing
   * newer, or one ran for the target within the minute).
   */
  uint64_t after_miss_lookups = 0;
  uint64_t after_miss_nothing_newer = 0;
  uint64_t self_publishes = 0;
  size_t last_publish_targets = 0;
  uint64_t soft_reputation_skips = 0;
  size_t soft_reputation_penalized_peers = 0;
  /**
   * Walk asks this host refused itself, so nothing reached the peer: its link caps, a yielding dial's headroom, or the
   * pace on helped walks' dials (help_dials_paced counts those too). No fact about the peer (docs/DHT.md § 8.2).
   */
  uint64_t asks_refused_here = 0;
  /**
   * Answered records skipped as "update needed": a newer `version`, a key or signature of an algorithm this build does
   * not know, or (once it verifies) an unknown critical extension.
   */
  uint64_t records_update_needed = 0;
  /** Answered records skipped as made by an older build (`version` below 2, or none). Not misbehaviour either. */
  uint64_t records_older = 0;
  /**
   * The wait before the next self publish after one every peer refused (a version it does not read, or no DHT);
   * 0 while publishes are heard.
   */
  int64_t publish_backoff_seconds = 0;
  /**
   * The wait before the next self publish while the closest to our key keep changing (DhtClient::
   * kPublishSettleFirstSeconds); 0 once a publish found the same closest as the one before. Set by heard publishes
   * only: after one nobody answered, it still shows the last heard one's, while the retry (or
   * `publish_backoff_seconds`) is what runs.
   */
  int64_t publish_settle_seconds = 0;
  /** Walking for askers (docs/DHT.md § 8.2): `help` set and taking part. */
  bool help = false;
  /** Walks run for askers, by what `help_priority` said of them; apart from `find_peer_issued`. */
  uint64_t help_walks_known = 0;
  uint64_t help_walks_strangers = 0;
  /** Walk asks answered from what an earlier walk for the same asker found or missed. */
  uint64_t help_answered_held = 0;
  /** Walk asks answered at their deadline, `unfinished` (§ 8.2). */
  uint64_t help_deadline_answers = 0;
  /** Walk asks that waited for a walk for their asker still settling after its deadline. */
  uint64_t help_waited = 0;
  /** Walk asks answered `unfinished` at once: one already waited for that walk. */
  uint64_t help_busy = 0;
  /** Helped walks' asks that failed at once: a dial past kHelpDialsPerNetworkPerMinute to its network. */
  uint64_t help_dials_paced = 0;
  /**
   * Helped walks that ended with no record while one of the closest they knew was refused here (asks_refused_here):
   * answered `walked: false`, no miss kept; apart from walks nobody answered.
   */
  uint64_t help_walks_not_looked = 0;
  /** Asks helped walks made, and of those the ones refused here (asks_refused_here counts the host's own too). */
  uint64_t help_asks = 0;
  uint64_t help_asks_refused_here = 0;
  /** Walk asks refused `rate_limited`, by the limit that refused them (§ 8.3). */
  uint64_t help_refused_helper = 0;
  uint64_t help_refused_strangers = 0;
  uint64_t help_refused_network = 0;
  uint64_t help_refused_asker = 0;
  /** Helped walks in flight now. */
  size_t help_in_flight = 0;
  /** How `FindPeer` looks up now, and which helper it asks first (docs/DHT.md § 8.4): what is in force. */
  DhtLookupMode lookup = DhtLookupMode::QueryPeers;
  DhtHelperOrder helper_order = DhtHelperOrder::InTurn;
  /**
   * Helped lookups (`Helped`): asks that left this host for a helper (one refused here, or to a helper with no address
   * known, is not one; one let go at the budget is), lookups that ended at their budget, and helpers held.
   */
  uint64_t helped_asks = 0;
  uint64_t helped_lookups_out_of_time = 0;
  size_t helpers_held = 0;
  /**
   * What the DHT did with the reach record's marks (docs/DHT.md § 4.2, Liveness): each INFO line it logged on acting on
   * one (a held-down peer passed over, once a mark; or a table entry removed as gone); the table entries removed as
   * gone; and the asks this host's own walks sent to a held-down peer at an address other than where it failed.
   */
  uint64_t reach_marks_acted_on = 0;
  uint64_t reach_gone_removed = 0;
  uint64_t reach_held_asked_elsewhere = 0;
  /**
   * An entry following its peer (docs/DHT.md § 4.2b): the asks sent to an entry's peer for its own record when it
   * linked in; the entries moved to the address its record answered names on the IP the link came from; the link-ins
   * whose ask was dropped at the minute's ceiling (DhtClient::kUpkeepAsksPerMinute); the answers whose record was older
   * than the one held; and the records not older that named no address on that IP.
   */
  uint64_t follow_asks = 0;
  uint64_t follow_moved = 0;
  uint64_t follow_dropped = 0;
  uint64_t follow_not_newer = 0;
  uint64_t follow_not_there = 0;
  /** The reach record is wired: the configuration's `reach_held_down` is set. Unwired, the DHT holds no peer down. */
  bool reach_wired = false;
};

/**
 * What a reach that just missed a peer tried here (docs/DHT.md § 4.4), for the lookup after its miss: the addresses
 * its dials of the peer tried since the reach started (PeerReachFacts::dial_failed_at and dial_tried, proved or not)
 * and the relays it had for the peer. A held record that names no other way was dialled in effect
 * (DhtClient::NoWayHere).
 */
struct DhtTriedHere {
  std::vector<std::string> addresses;
  std::vector<std::string> relays;
};

/** What the reach record holds against a peer it holds down (docs/DHT.md § 4.2, Liveness). */
struct DhtReachMark {
  /** Failures taken in a row (the record's `fails_in_row`). */
  int fails_in_row = 0;
  /**
   * The addresses the last one was taken at (the record's `failed_at`): the mark holds the peer at these, and a hint or
   * a record naming it elsewhere is asked there (a peer that moved). Empty: not known, and it holds the peer at every
   * address.
   */
  std::vector<std::string> failed_at;
};

/** What `help_priority` says of an asker (docs/DHT.md § 8.3): one the consumer knows, or a stranger. */
enum class DhtHelpPriority { Known, Stranger };

/**
 * A helper's limits on the walks it runs for askers (docs/DHT.md § 8.3), each held within the one above it: the
 * strangers' pool is a share of the helper's, and the network limit a share of the strangers' pool. Starting values.
 */
struct DhtHelpLimits {
  /** The helper's: walks in flight, and walks begun in a minute. */
  size_t in_flight = 8;
  size_t per_minute = 120;
  /** Strangers together (`help_priority` says Stranger): known askers always keep the rest. */
  size_t strangers_in_flight = 6;
  size_t strangers_per_minute = 90;
  /**
   * Strangers from one network (an IPv4 /24 or IPv6 /48, for a carried asker that of the direct link under its carrier),
   * in flight and begun in a minute: half the strangers' pool. 0 in either closes the pool to strangers.
   */
  size_t network_in_flight = 3;
  size_t network_per_minute = 45;
  /** One asker (PeerId), whatever kind of host it is. */
  size_t asker_in_flight = 1;
  size_t asker_per_minute = 6;
};

/** A helped walk's hard deadline, from the ask's arrival (docs/DHT.md § 8.2). */
inline constexpr int64_t kHelpWalkDeadlineMs = 8000;
/**
 * The read timeout a server binds its DHT channels with: a helped walk's answer leaves by its 8 s deadline, before the
 * channel would reset (docs/DHT.md § 8.2).
 */
inline constexpr int64_t kDhtServeReadTimeoutMs = 12000;
/** An asker's wait for a helper's answer to a `walk` ask, before the channel's open (docs/DHT.md § 8.2). */
inline constexpr int64_t kHelpedAskTimeoutMs = 10000;
/**
 * The pace of a helper's helped walks' dials (docs/DHT.md § 6, § 8.2): at most this many a minute to addresses in one
 * network (`NetworkOfAddress`: a /24 or /48; every hostname one). An ask past it fails at once, sending nothing; an ask
 * over a link the helper already has is not a dial.
 */
inline constexpr size_t kHelpDialsPerNetworkPerMinute = 12;

/** A helped lookup asks at most this many helpers (docs/DHT.md § 8.4); a helper skipped unasked does not count. */
inline constexpr size_t kHelpersAskedPerLookup = 3;
/**
 * A helped lookup looks at most this far down its order of the helpers, asked or skipped (held, or refused here): the
 * list is the consumer's, and this bounds the skipping.
 */
inline constexpr size_t kHelpersLookedAtPerLookup = 8;
/**
 * A helped lookup's whole time (docs/DHT.md § 8.4): the first helper and its one ask again, then one more. At it the
 * lookup fails `Timeout`, which is no miss, and lets go of the ask still in flight.
 */
inline constexpr int64_t kHelpedLookupBudgetMs = 24000;
/**
 * A helper's `retry_after_ms` is taken within these bounds (docs/DHT.md § 8.4): below the least is the least, above the
 * most (the soft reputation's cooldown) is the most, and absent (or not a whole number) is kRetryAfterAbsentMs.
 */
inline constexpr int64_t kRetryAfterLeastMs = 1000;
inline constexpr int64_t kRetryAfterMostMs = 300000;
inline constexpr int64_t kRetryAfterAbsentMs = 10000;
/**
 * `ByTarget`: a helped `NotFound` moves the target's next lookup one further in its order, kept this long after the
 * miss, for at most kHelperShiftTargets targets (the oldest goes first). Each such miss shows the target to one more
 * helper (docs/DHT.md § 8.4).
 */
inline constexpr int64_t kHelperShiftMs = 30 * 60 * 1000;
inline constexpr size_t kHelperShiftTargets = 1024;
/** The least `helper_order_secret` taken for `ByTarget`; a shorter one leaves the order `InTurn`. */
inline constexpr size_t kHelperOrderSecretLeastBytes = 16;

struct AmpDhtProtocolConfig {
  std::string local_peer_id;
  std::vector<std::string> listen_multiaddrs;
  /** Live addresses to publish (they follow network changes); unset: `listen_multiaddrs`. */
  std::function<std::vector<std::string>()> current_listen_multiaddrs;
  /**
   * The relays this host names, best first (HR005): published in the self record's relays entry, signed with it. A
   * change publishes again, as a move does. Unset or empty: no entry.
   */
  std::function<std::vector<std::string>()> current_relays;
  /** The publish gate's reachability half: false while reachability is Blocked. Unset: open. */
  std::function<bool()> may_publish;
  /**
   * Liveness (docs/DHT.md § 4.2, D5): the reach record holds this peer down. Not dialled for a lookup or a store at the
   * addresses its mark names (`reach_mark`), and passed over in the routing table until it is `reach_gone`. A peer
   * whose link is up counts as alive whatever it says, and a query peer (`query_peer_keys`) is never held down: in
   * this host's own outage every dial fails, and the query peers are what bring it back.
   */
  std::function<bool(const std::string& peer_id)> reach_held_down;
  /**
   * The held-down peer has failed often enough to leave the routing table (docs/DHT.md § 4.2): SweepHeldDown, and a
   * full bucket's oldest due a ping, remove it. A peer held down and not gone stays in the table, passed over where its
   * mark holds it until the record lets it be dialled again. Unset: `reach_held_down` (a peer held down leaves at
   * once). As WireDhtReach wires it: held down, with a second failure at least a minute after the first (a failure in
   * a row; ReachGone, include/mesh/reach/PeerReachSelect.h).
   */
  std::function<bool(const std::string& peer_id)> reach_gone;
  /** The mark on a peer `reach_held_down` names (DhtReachMark). Unset: none known, the peer held at every address. */
  std::function<DhtReachMark(const std::string& peer_id)> reach_mark;
  /**
   * The self record's signing key pair (ML-DSA-65). Not read when the protocol has a device signer
   * (AmpDhtProtocol::SetDeviceSigner), which MeshHost::Start gives it from the host's identity (MeshIdentityConfig).
   * device_signing_secret is deprecated since v16.1.0 (docs/NEXT_MAJOR.md): give a signer instead.
   */
  std::vector<uint8_t> device_signing_secret;
  std::vector<uint8_t> device_signing_public;
  MeshDhtConfig tunables{};
  /**
   * Amp dial keys (AmpRuntime::RegisterEndpoint) to query. Unset (the default): MeshHost::ConfigureAmpDht fills in the
   * mesh's own (MeshHost::QueryPeerKeys) and keeps them current. Set, even empty: exactly that list, never derived —
   * empty asks nobody (v16.0.0; before it, an empty list plus `derive_query_peers_when_empty`). Assigning an empty
   * vector compiles and asks nobody: it no longer means "the mesh's own" (README, "Moving a pin to v16.0.0").
   */
  std::optional<std::vector<std::string>> query_peer_keys;
  bool participate = false;
  /**
   * Walk for askers that set `walk` (docs/DHT.md § 8.2), within `help_limits`. Only a host that takes part helps:
   * without `participate` this is ignored.
   */
  bool help = false;
  /** The operator's limits on helped walks (§ 8.3). */
  DhtHelpLimits help_limits{};
  /**
   * Which askers the consumer knows (§ 8.3): known askers use the whole of the helper's limits, strangers share the
   * strangers' pool. Given the asker only, never the target. Called on the server's worker for each helped ask that
   * would start a walk: must not block. Unset: every asker is a stranger.
   */
  std::function<DhtHelpPriority(const std::string& asker)> help_priority;
  /**
   * How `FindPeer` looks up a record it does not hold (docs/DHT.md § 8.4). Unset: `Walk` for a host that takes part,
   * `QueryPeers` for one that does not (the behaviour before v16.7.0). `Walk` needs `participate`: without it the mode
   * stays `QueryPeers` and an error is logged. The mode in force: `AmpDhtProtocol::Lookup()`, the status's `lookup`.
   */
  std::optional<DhtLookupMode> lookup;
  /**
   * The helpers a `Helped` lookup asks, as Amp dial keys (as `query_peer_keys`), apart from the query peers: those stay
   * what the host publishes to and bootstraps from. Empty: a helped lookup fails `NoHelpers` at once. A Configure with a
   * new list changes it for the lookups after.
   */
  std::vector<std::string> helpers;
  /** Which helper a helped lookup asks first (§ 8.4). */
  DhtHelperOrder helper_order = DhtHelperOrder::InTurn;
  /**
   * `ByTarget`'s key: the consumer keeps it across restarts so each target keeps its helper. Empty: one is drawn when
   * the protocol is first configured and lasts the process, so the helper a target goes to changes at each restart.
   * Shorter than kHelperOrderSecretLeastBytes: `ByTarget` is refused, the order in force is `InTurn` and an error is
   * logged.
   */
  std::vector<uint8_t> helper_order_secret;
  /** Published in signed record when participate (from Node mesh capabilities). */
  bool publish_circuit_relay = false;
  bool publish_media_relay = false;
};

} // namespace pp::mesh
