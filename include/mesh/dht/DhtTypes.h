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
 * domain in its signed bytes): 2 since the release-1 cutover (docs/DHT.md § 4.5b), the floor and
 * the only version this build reads. A newer one is "update needed", an older one (or none) "made by an older build";
 * neither is ever counted as misbehaviour (`PeerRoutingRecordSupportOf`). The DHT wire's own `version` stays 1.
 */
inline constexpr int kPeerRoutingRecordVersion = 2;

/** Relay caps in DHT records (n2-caps); same vocabulary as directory mesh_node. */
struct PeerRoutingCapabilities {
  bool circuit_relay = false;
  bool media_relay = false;
};

struct PeerRoutingRecord {
  std::string peer_id;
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
};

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
  uint64_t inbound_find_peer = 0;
  uint64_t inbound_store = 0;
  uint64_t inbound_rate_limited = 0;
  uint64_t store_rejected = 0;
  uint64_t find_peer_issued = 0;
  uint64_t self_publishes = 0;
  size_t last_publish_targets = 0;
  uint64_t soft_reputation_skips = 0;
  size_t soft_reputation_penalized_peers = 0;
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
};

/** One ask of a DHT walk (AmpDhtProtocolConfig::ask_trace). */
struct DhtAskTrace {
  /** The PeerId the walk is toward (the host's own for publishing; a refresh's random one). */
  std::string target;
  /** The one asked (its dial key). */
  std::string peer;
  /** Where the runtime dials it as it is asked (its first dial address), empty if it had none. */
  std::string dialled;
  bool answered = false;
  /** Why not, when it did not answer. */
  std::string error;
  /** It answered with a record for the target that checked. */
  bool record = false;
  /** The `closer_peers` it gave that read well: whom it hinted, and at which address. */
  std::vector<DhtCloserPeer> hints;
};

/** The end of one DHT walk (AmpDhtProtocolConfig::walk_trace). */
struct DhtWalkTrace {
  std::string target;
  size_t asked = 0;
  size_t answered = 0;
  bool found = false;
};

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
   * Liveness (docs/DHT.md D5): the reach record holds this peer down — not dialled for a lookup,
   * and out of the routing table. A peer whose link is up counts as alive whatever it says.
   */
  std::function<bool(const std::string& peer_id)> reach_held_down;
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
  /** Published in signed record when participate (from Node mesh capabilities). */
  bool publish_circuit_relay = false;
  bool publish_media_relay = false;
  /**
   * Called for each ask of each walk (the host's own lookups, publishing, refresh) and at each walk's end: for a lab
   * or a debug view. They name whom the host looks up, so mesh never logs them; whoever sets them keeps that private.
   * They run on the ask's thread and must not block. Unset: none.
   */
  std::function<void(const DhtAskTrace&)> ask_trace;
  std::function<void(const DhtWalkTrace&)> walk_trace;
};

} // namespace pp::mesh
