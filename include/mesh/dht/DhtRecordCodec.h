#pragma once

#include "mesh/dht/DhtTypes.h"

#include "common/CodedFailure.h"
#include "common/Error.h"
#include "common/Value.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>
namespace pp::mesh {

/**
 * `PeerRoutingRecord` v2 (docs/DHT.md § 4.5a, § 4.5b; frozen in pp-specs vectors/dht_record_vectors.json). Its signed
 * bytes:
 *
 *   "pp-mesh:dht-record" 00 ‖ u8 2
 *   ‖ Len("type=peer_routing") ‖ Len(peer_id) ‖ Len("seq=<decimal>") ‖ Len("ttl_seconds=<decimal>")
 *   ‖ Len("issued_at=<decimal>") ‖ u32 n ‖ n × Len(multiaddr) ‖ u8 caps_present [‖ u8 circuit_relay ‖ u8 media_relay]
 *   ‖ ext area                                     (u64 BE length ‖ entries: pp-cpp-common ExtArea)
 *
 * Len(x) is a u32 BE byte length, then the UTF-8 bytes: the fields from `type=peer_routing` on are v1's, unchanged; the
 * domain lost its `-v1`, the `sign_version=1` line became the version byte, and the extension area is new and last.
 */
inline constexpr std::string_view kPeerRoutingRecordDomain = "pp-mesh:dht-record";

std::vector<uint8_t> BuildPeerRoutingSignBytes(const PeerRoutingRecord& record);

/**
 * Why a record is refused, by the step of the receiver's order (docs/DHT.md § 4.5a) that refuses it: 1 version
 * (`Older`, `NewerVersion`), 2 parse (`Malformed`), 3 algorithms (`UnknownAlgorithm`), 4 signature (`BadSignature`),
 * 5 extensions (`UnknownCritical`). Only `BadSignature` (and `Malformed`) is the sender's fault; the rest are versions.
 */
enum class PeerRoutingRecordErr : int32_t {
  /** `version` missing or below 2 (a v1 record): made by an older build, outside the range. Not a forgery. */
  Older = 1,
  /** `version` above 2 (or not an integer): update needed — nothing parsed or verified. */
  NewerVersion = 2,
  /** Bad fields: type, peer_id, multiaddrs, `ext_b64`, a typed blob's id 0 or size. */
  Malformed = 3,
  /** The key or signature names an algorithm this build does not know: update needed — nothing verified. */
  UnknownAlgorithm = 4,
  /** The signature does not hold, or the key is not the record's subject's: a forgery. */
  BadSignature = 5,
  /** It verifies, and carries a critical extension entry this build does not understand: update needed. */
  UnknownCritical = 6,
};
using PeerRoutingRecordFailure = CodedFailure<PeerRoutingRecordErr>;
template <typename T>
using PeerRoutingRecordRoe = CodedRoe<T, PeerRoutingRecordErr>;

/** `NewerVersion`, `UnknownAlgorithm`, `UnknownCritical`: this build is behind, not the sender wrong. */
bool PeerRoutingRecordNeedsUpdate(PeerRoutingRecordErr err);
/** The refusal's name in the vector file: `older`, `newer_version`, `malformed`, `unknown_algorithm`, … */
std::string_view PeerRoutingRecordErrName(PeerRoutingRecordErr err);

/** The outside version (step 1 of the receiver's order), before any parse or signature check. */
enum class PeerRoutingRecordSupport : int32_t {
  Supported = 0,
  /** Its `version` is newer than this build reads, or not a number: update needed. */
  UnsupportedVersion,
  /** Its `version` is below the floor (2), or missing: made by an older build. */
  OlderVersion,
};

/**
 * The record's `version`: 2 is supported, and 3 when the record carries no address (a `multiaddrs` absent or empty);
 * 3 with addresses is not a form this build reads (`UnsupportedVersion`). Neither other answer is misbehaviour: a record that is not supported is
 * skipped (counted as update needed, or older) and never held against the peer that served it; a STORE of one is
 * refused `bad_version`.
 */
PeerRoutingRecordSupport PeerRoutingRecordSupportOf(const common::Object& object);

/** The version `record` is written and signed at: 3 with no address, else 2 (docs/DHT.md § 8.5). */
int PeerRoutingRecordVersionOf(const PeerRoutingRecord& record);

/**
 * The record's JSON: its version (`PeerRoutingRecordVersionOf`), `ext_b64` only when the area is not empty, typed
 * `signature_b64` and `public_key_b64`.
 */
common::Object PeerRoutingRecordToObject(const PeerRoutingRecord& record);

/**
 * Steps 1–3 of the receiver's order: the version (`Older`, `NewerVersion`), the fields (`Malformed`: also an `ext_b64`
 * that is not base64 of a valid area, a missing signature, a typed blob with id 0 or the wrong size, a v2 record with
 * no address, a v3 record that names no relay), then the
 * algorithms of the signature and of the key when present (`UnknownAlgorithm`). Nothing is verified here.
 */
PeerRoutingRecordRoe<PeerRoutingRecord> PeerRoutingRecordFromObject(const common::Object& object);

/**
 * `record` signed with a raw ML-DSA-65 secret key: `signature_b64` becomes the typed signature (id 1). A record with
 * no address and no relay named is refused: no reader would take it.
 */
Roe<PeerRoutingRecord> SignPeerRoutingRecord(PeerRoutingRecord record, std::span<const uint8_t> device_signing_secret);

/** A raw ML-DSA-65 public key as the record's `public_key_b64` (the typed blob, id 1, in base64). */
Roe<std::string> PeerRoutingPublicKeyB64(std::span<const uint8_t> ml_dsa_65_public_key);

/**
 * Step 4 with a key the caller already trusts for the subject (its authenticated session key, raw ML-DSA-65): the
 * typed signature must be of that algorithm (`BadSignature` otherwise) and hold over the rebuilt signed bytes. The
 * extensions are not looked at (`PeerRoutingRecordHasUnknownCritical`).
 */
PeerRoutingRecordRoe<void> VerifyPeerRoutingRecord(const PeerRoutingRecord& record,
                                                   std::span<const uint8_t> signing_public_key);

/**
 * Step 4 for a record checked on its own: it carries a typed public key (`Malformed` if none), of the signature's
 * algorithm, whose raw key derives its PeerId, and its signature holds (`BadSignature` otherwise). How a record
 * answered by another node is accepted.
 */
PeerRoutingRecordRoe<void> VerifyPeerRoutingRecordStandalone(const PeerRoutingRecord& record);

/**
 * Step 5, after the signature holds: a critical entry this build does not understand (none is defined at release
 * 1). Such a record is "update needed": not stored, not used.
 */
bool PeerRoutingRecordHasUnknownCritical(const PeerRoutingRecord& record);

/**
 * The whole receiver's order for a record checked on its own (steps 1–5): `PeerRoutingRecordFromObject`, then
 * `VerifyPeerRoutingRecordStandalone`, then `UnknownCritical`. Semantics (expiry, seq) are the caller's.
 */
PeerRoutingRecordRoe<PeerRoutingRecord> ReadPeerRoutingRecord(const common::Object& object);

bool PeerRoutingRecordExpired(const PeerRoutingRecord& record, int64_t now_seconds, int64_t grace_seconds = 60);

/**
 * The relays the record's peer names (home-reach HR005; mesh-types RelayNames.h): an extension entry of type
 * kPeerRoutingExtRelays, not critical, so a reader that does not know it keeps it and the record still verifies.
 * Value: u8 count ‖ count × (u8 length ‖ PeerId as UTF-8). Signed with the rest: whoever passes the record on cannot
 * change them. Type 0x0009 since v15.1.0 (pp-specs' extension type registry); 14.2.0–15.0.x wrote 0x0001, which a
 * reader now keeps as an entry it does not know.
 */
inline constexpr uint16_t kPeerRoutingExtRelays = 0x0009;
/** The record's named relays as a reader keeps them (NamedRelays, the record's own PeerId dropped); none: empty. */
std::vector<std::string> PeerRoutingRecordRelays(const PeerRoutingRecord& record);
/**
 * Set (or, with none, remove) the relays entry, before signing. Kept as NamedRelays keeps them. Every other entry
 * stays as it is, a 0x0001 among them.
 */
void SetPeerRoutingRecordRelays(PeerRoutingRecord& record, const std::vector<std::string>& relays);

/** Where a DHT contact is dialled: the record's first ADP multiaddr, else its first; empty if none. */
std::string PeerRoutingRecordDialAddr(const PeerRoutingRecord& record);

common::Value DhtCloserPeersToArray(const std::vector<DhtCloserPeer>& peers);
/**
 * A response's `closer_peers`: at most `max`, each a base58 PeerId with a multiaddr that ends in
 * that PeerId, no duplicates; malformed entries are skipped.
 */
std::vector<DhtCloserPeer> DhtCloserPeersFromResponse(const common::Object& response, size_t max = kDhtCloserPeers);

/** Map DHT record → directory-shaped node for hop policy (n2-caps). */
MeshDirectoryNode MeshDirectoryNodeFromDhtRecord(const PeerRoutingRecord& record);
std::vector<MeshDirectoryNode> MeshDirectoryNodesFromDhtRecords(const std::vector<PeerRoutingRecord>& records);

} // namespace pp::mesh
