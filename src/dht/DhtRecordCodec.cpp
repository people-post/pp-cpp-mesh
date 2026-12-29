#include "mesh/dht/DhtRecordCodec.h"

#include "mesh/dht/DhtKey.h"
#include "mesh/types/RelayNames.h"

#include "amp/link/PeerId.h"
#include "common/Utilities.h"
#include "crypto/AlgId.h"
#include "crypto/MlDsa.h"
#include "crypto/SodiumUtil.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <optional>
#include <string_view>

namespace pp::mesh {
namespace {

void AppendU32Be(std::vector<uint8_t>& out, uint32_t value) {
  out.push_back(static_cast<uint8_t>((value >> 24) & 0xff));
  out.push_back(static_cast<uint8_t>((value >> 16) & 0xff));
  out.push_back(static_cast<uint8_t>((value >> 8) & 0xff));
  out.push_back(static_cast<uint8_t>(value & 0xff));
}

void AppendLenPrefixedUtf8(std::vector<uint8_t>& out, std::string_view text) {
  AppendU32Be(out, static_cast<uint32_t>(text.size()));
  out.insert(out.end(), text.begin(), text.end());
}

/** Base64 of possibly nothing: crypto::Base64Decode must not be given an empty string (libsodium gets a null pointer). */
Roe<crypto::ByteVector> DecodeB64(const std::string& b64) {
  if (b64.empty()) {
    return crypto::ByteVector{};
  }
  return crypto::Base64Decode(b64);
}

PeerRoutingRecordFailure Fail(const PeerRoutingRecordErr err, std::string message) {
  return PeerRoutingRecordFailure::Of(err, std::move(message));
}

/** A typed blob in base64 (steps 2–3): not base64, id 0 or a wrong size → Malformed; an unknown id → UnknownAlgorithm. */
PeerRoutingRecordRoe<crypto::TypedBlob> DecodeTypedB64(const crypto::BlobKind kind, const std::string& b64,
                                                       const std::string_view field) {
  auto bytes = DecodeB64(b64);
  if (!bytes) {
    return Fail(PeerRoutingRecordErr::Malformed, std::string(field) + " is not base64");
  }
  auto blob = crypto::DecodeTypedBlob(kind, *bytes);
  if (!blob) {
    if (crypto::IsUnknownAlgorithm(blob.error())) {
      return Fail(PeerRoutingRecordErr::UnknownAlgorithm,
                  std::string(field) + ": an algorithm this build does not know (update needed)");
    }
    return Fail(PeerRoutingRecordErr::Malformed, std::string(field) + ": " + blob.error().message);
  }
  return std::move(*blob);
}

} // namespace

int PeerRoutingRecordVersionOf(const PeerRoutingRecord& record) {
  return record.multiaddrs.empty() ? kPeerRoutingRecordRelaysOnlyVersion : kPeerRoutingRecordVersion;
}

std::vector<uint8_t> BuildPeerRoutingSignBytes(const PeerRoutingRecord& record) {
  std::vector<uint8_t> out;
// GCC 12 at -O2 and up warns falsely that this insert into an empty vector overflows (inside the standard library's
// memmove; GCC 13 does not): the code is right as written.
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ == 12
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif
  out.insert(out.end(), kPeerRoutingRecordDomain.begin(), kPeerRoutingRecordDomain.end());
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ == 12
#pragma GCC diagnostic pop
#endif
  out.push_back(0x00);
  out.push_back(static_cast<uint8_t>(PeerRoutingRecordVersionOf(record))); // the record's own: 2 cannot pass as 3
  AppendLenPrefixedUtf8(out, "type=peer_routing");
  AppendLenPrefixedUtf8(out, record.peer_id);
  AppendLenPrefixedUtf8(out, "seq=" + std::to_string(record.seq));
  AppendLenPrefixedUtf8(out, "ttl_seconds=" + std::to_string(record.ttl_seconds));
  AppendLenPrefixedUtf8(out, "issued_at=" + std::to_string(record.issued_at));
  AppendU32Be(out, static_cast<uint32_t>(record.multiaddrs.size()));
  for (const std::string& ma : record.multiaddrs) {
    AppendLenPrefixedUtf8(out, ma);
  }
  const uint8_t caps_present = record.capabilities.has_value() ? 1 : 0;
  out.push_back(caps_present);
  if (record.capabilities) {
    out.push_back(record.capabilities->circuit_relay ? 1 : 0);
    out.push_back(record.capabilities->media_relay ? 1 : 0);
  }
  record.ext.AppendTo(out); // last
  return out;
}

bool PeerRoutingRecordNeedsUpdate(const PeerRoutingRecordErr err) {
  return err == PeerRoutingRecordErr::NewerVersion || err == PeerRoutingRecordErr::UnknownAlgorithm ||
         err == PeerRoutingRecordErr::UnknownCritical;
}

std::string_view PeerRoutingRecordErrName(const PeerRoutingRecordErr err) {
  switch (err) {
    case PeerRoutingRecordErr::Older:
      return "older";
    case PeerRoutingRecordErr::NewerVersion:
      return "newer_version";
    case PeerRoutingRecordErr::Malformed:
      return "malformed";
    case PeerRoutingRecordErr::UnknownAlgorithm:
      return "unknown_algorithm";
    case PeerRoutingRecordErr::BadSignature:
      return "bad_signature";
    case PeerRoutingRecordErr::UnknownCritical:
      return "unknown_critical";
  }
  return "unknown";
}

PeerRoutingRecordSupport PeerRoutingRecordSupportOf(const common::Object& object) {
  if (!object.contains("version")) {
    return PeerRoutingRecordSupport::OlderVersion; // v1 always wrote 1; a record without one is older still
  }
  const std::optional<int64_t> version = object.getIf<int64_t>("version");
  if (!version) {
    return PeerRoutingRecordSupport::UnsupportedVersion; // not a number: not one this build reads
  }
  if (*version < kPeerRoutingRecordVersion) {
    return PeerRoutingRecordSupport::OlderVersion;
  }
  if (*version == kPeerRoutingRecordRelaysOnlyVersion) {
    // Only a record with no address is 3 (docs/DHT.md § 8.5); 3 with addresses is a form a later build may define.
    const common::Array* mas = object.getArray("multiaddrs");
    const bool no_address = !object.contains("multiaddrs") || (mas && mas->elements.empty());
    return no_address ? PeerRoutingRecordSupport::Supported : PeerRoutingRecordSupport::UnsupportedVersion;
  }
  if (*version > kPeerRoutingRecordVersion) {
    return PeerRoutingRecordSupport::UnsupportedVersion;
  }
  return PeerRoutingRecordSupport::Supported;
}

common::Object PeerRoutingRecordToObject(const PeerRoutingRecord& record) {
  common::Object object;
  object.set("type", "peer_routing");
  object.set("version", int64_t{PeerRoutingRecordVersionOf(record)});
  object.set("peer_id", record.peer_id);
  object.set("seq", record.seq);
  object.set("ttl_seconds", record.ttl_seconds);
  object.set("issued_at", record.issued_at);
  std::vector<common::Value> mas;
  mas.reserve(record.multiaddrs.size());
  for (const std::string& ma : record.multiaddrs) {
    mas.emplace_back(ma);
  }
  object.set("multiaddrs", common::makeArray(std::move(mas)));
  if (record.capabilities) {
    common::Object caps;
    caps.set("circuit_relay", record.capabilities->circuit_relay);
    caps.set("media_relay", record.capabilities->media_relay);
    object.set("capabilities", caps);
  }
  if (!record.ext.empty()) {
    object.set("ext_b64", crypto::Base64Encode(record.ext.EncodeEntries())); // writers omit an empty area
  }
  object.set("signature_b64", record.signature_b64);
  if (!record.public_key_b64.empty()) {
    object.set("public_key_b64", record.public_key_b64);
  }
  return object;
}

PeerRoutingRecordRoe<PeerRoutingRecord> PeerRoutingRecordFromObject(const common::Object& object) {
  // 1. The version, before anything else.
  switch (PeerRoutingRecordSupportOf(object)) {
    case PeerRoutingRecordSupport::UnsupportedVersion:
      return Fail(PeerRoutingRecordErr::NewerVersion, "unsupported dht record version or form (update needed)");
    case PeerRoutingRecordSupport::OlderVersion:
      return Fail(PeerRoutingRecordErr::Older, "dht record version below 2 (made by an older build)");
    case PeerRoutingRecordSupport::Supported:
      break;
  }
  // 2. The fields.
  PeerRoutingRecord record;
  if (object.getString("type").value_or("") != "peer_routing") {
    return Fail(PeerRoutingRecordErr::Malformed, "invalid dht record type");
  }
  record.peer_id = object.getString("peer_id").value_or("");
  if (record.peer_id.empty()) {
    return Fail(PeerRoutingRecordErr::Malformed, "missing peer_id");
  }
  record.seq = object.getIf<int64_t>("seq").value_or(0);
  record.ttl_seconds = object.getIf<int64_t>("ttl_seconds").value_or(0);
  record.issued_at = object.getIf<int64_t>("issued_at").value_or(0);
  if (const common::Array* mas = object.getArray("multiaddrs")) {
    for (const common::Value& item : mas->elements) {
      if (auto ma = common::asString(item)) {
        record.multiaddrs.push_back(*ma);
      }
    }
  }
  const bool relays_only = object.getIf<int64_t>("version") == kPeerRoutingRecordRelaysOnlyVersion; // step 1: none
  if (record.multiaddrs.empty() && !relays_only) {
    return Fail(PeerRoutingRecordErr::Malformed, "missing multiaddrs");
  }
  for (const std::string& ma : record.multiaddrs) {
    if (pp::amp::PeerIdFromMultiaddr(ma) != record.peer_id) {
      return Fail(PeerRoutingRecordErr::Malformed, "multiaddr peer_id mismatch");
    }
  }
  if (const common::Object* caps = object.getObject("capabilities")) {
    PeerRoutingCapabilities parsed_caps;
    parsed_caps.circuit_relay = caps->getIf<bool>("circuit_relay").value_or(false);
    parsed_caps.media_relay = caps->getIf<bool>("media_relay").value_or(false);
    record.capabilities = parsed_caps;
  }
  if (object.contains("ext_b64")) { // absent: the empty area
    const std::optional<std::string> ext_b64 = object.getString("ext_b64");
    if (!ext_b64) {
      return Fail(PeerRoutingRecordErr::Malformed, "ext_b64 is not a string");
    }
    auto entries = DecodeB64(*ext_b64);
    if (!entries) {
      return Fail(PeerRoutingRecordErr::Malformed, "ext_b64 is not base64");
    }
    auto area = pp::ExtArea::DecodeEntries(*entries);
    if (!area) {
      return Fail(PeerRoutingRecordErr::Malformed,
                  "ext_b64: " + std::string(pp::ExtArea::ErrName(area.error().GetCode())));
    }
    record.ext = std::move(*area);
  }
  if (relays_only && PeerRoutingRecordRelays(record).empty()) {
    return Fail(PeerRoutingRecordErr::Malformed, "no multiaddrs and no relay named");
  }
  record.signature_b64 = object.getString("signature_b64").value_or("");
  if (record.signature_b64.empty()) {
    return Fail(PeerRoutingRecordErr::Malformed, "missing signature_b64");
  }
  record.public_key_b64 = object.getString("public_key_b64").value_or("");
  // 3. The algorithms (and the typed blobs' sizes).
  if (auto signature = DecodeTypedB64(crypto::BlobKind::kSignature, record.signature_b64, "signature_b64");
      !signature) {
    return signature.error();
  }
  if (!record.public_key_b64.empty()) {
    if (auto key = DecodeTypedB64(crypto::BlobKind::kSignaturePublicKey, record.public_key_b64, "public_key_b64");
        !key) {
      return key.error();
    }
  }
  return record;
}

Roe<PeerRoutingRecord> SignPeerRoutingRecord(PeerRoutingRecord record, std::span<const uint8_t> device_signing_secret) {
  if (device_signing_secret.size() != crypto::kMlDsa65SecretKeyBytes) {
    return Error("invalid signing secret size");
  }
  if (record.multiaddrs.empty() && PeerRoutingRecordRelays(record).empty()) {
    return Error("a dht record with no multiaddrs names at least one relay");
  }
  const auto sign_bytes = BuildPeerRoutingSignBytes(record);
  auto signature =
      crypto::MlDsa::Sign(device_signing_secret, std::span<const uint8_t>(sign_bytes)); // no copy of the key
  if (!signature) {
    return signature.error();
  }
  auto typed = crypto::EncodeTypedBlob(crypto::BlobKind::kSignature, crypto::kSignatureAlgMlDsa65, *signature);
  if (!typed) {
    return typed.error();
  }
  record.signature_b64 = crypto::Base64Encode(*typed);
  return record;
}

Roe<std::string> PeerRoutingPublicKeyB64(std::span<const uint8_t> ml_dsa_65_public_key) {
  auto typed = crypto::EncodeTypedBlob(crypto::BlobKind::kSignaturePublicKey, crypto::kSignatureAlgMlDsa65,
                                       ml_dsa_65_public_key);
  if (!typed) {
    return typed.error();
  }
  return crypto::Base64Encode(*typed);
}

PeerRoutingRecordRoe<void> VerifyPeerRoutingRecord(const PeerRoutingRecord& record,
                                                   std::span<const uint8_t> signing_public_key) {
  if (signing_public_key.size() != crypto::kMlDsa65PublicKeyBytes) {
    return Fail(PeerRoutingRecordErr::BadSignature, "signing key is not an ml-dsa-65 key");
  }
  auto signature = DecodeTypedB64(crypto::BlobKind::kSignature, record.signature_b64, "signature_b64");
  if (!signature) {
    return signature.error();
  }
  if (signature->alg->id != crypto::kSignatureAlgMlDsa65) {
    return Fail(PeerRoutingRecordErr::BadSignature, "signature of another algorithm than its key");
  }
  const auto sign_bytes = BuildPeerRoutingSignBytes(record);
  crypto::ByteVector public_key(signing_public_key.begin(), signing_public_key.end());
  auto verified = crypto::MlDsa::Verify(public_key, sign_bytes, signature->body);
  if (!verified || !*verified) {
    return Fail(PeerRoutingRecordErr::BadSignature, "bad signature");
  }
  return {};
}

PeerRoutingRecordRoe<void> VerifyPeerRoutingRecordStandalone(const PeerRoutingRecord& record) {
  if (record.public_key_b64.empty()) {
    return Fail(PeerRoutingRecordErr::Malformed, "record carries no public key");
  }
  auto key = DecodeTypedB64(crypto::BlobKind::kSignaturePublicKey, record.public_key_b64, "public_key_b64");
  if (!key) {
    return key.error();
  }
  if (key->alg->id != crypto::kSignatureAlgMlDsa65) { // the only key a PeerId (key type 4) derives from today
    return Fail(PeerRoutingRecordErr::BadSignature, "public key of another algorithm than its PeerId");
  }
  if (pp::amp::PeerIdFromIdentityKey(key->body) != record.peer_id) { // identities hash the raw key
    return Fail(PeerRoutingRecordErr::BadSignature, "public key does not derive the record's peer_id");
  }
  return VerifyPeerRoutingRecord(record, key->body);
}

bool PeerRoutingRecordHasUnknownCritical(const PeerRoutingRecord& record) {
  return record.ext.HasUnknownCritical(std::span<const uint16_t>{}); // no critical entry type is defined
}

PeerRoutingRecordRoe<PeerRoutingRecord> ReadPeerRoutingRecord(const common::Object& object) {
  auto record = PeerRoutingRecordFromObject(object);
  if (!record) {
    return record.error();
  }
  if (auto verified = VerifyPeerRoutingRecordStandalone(*record); !verified) {
    return verified.error();
  }
  if (PeerRoutingRecordHasUnknownCritical(*record)) {
    return Fail(PeerRoutingRecordErr::UnknownCritical, "unknown critical extension (update needed)");
  }
  return record;
}

std::string PeerRoutingRecordDialAddr(const PeerRoutingRecord& record) {
  for (const std::string& ma : record.multiaddrs) {
    if (ma.find("/adp/") != std::string::npos) {
      return ma;
    }
  }
  return record.multiaddrs.empty() ? std::string() : record.multiaddrs.front();
}

common::Value DhtCloserPeersToArray(const std::vector<DhtCloserPeer>& peers) {
  std::vector<common::Value> elements;
  elements.reserve(peers.size());
  for (const DhtCloserPeer& peer : peers) {
    common::Object entry;
    entry.set("peer_id", peer.peer_id);
    entry.set("multiaddr", peer.multiaddr);
    elements.emplace_back(std::make_shared<common::Object>(std::move(entry)));
  }
  return common::makeArray(std::move(elements));
}

std::vector<DhtCloserPeer> DhtCloserPeersFromResponse(const common::Object& response, const size_t max) {
  std::vector<DhtCloserPeer> out;
  const common::Array* entries = response.getArray("closer_peers");
  if (!entries) {
    return out;
  }
  for (const common::Value& item : entries->elements) {
    if (out.size() >= max) {
      break;
    }
    const common::Object* entry = common::asObject(item);
    if (!entry) {
      continue;
    }
    DhtCloserPeer peer{entry->getString("peer_id").value_or(""), entry->getString("multiaddr").value_or("")};
    if (peer.peer_id.empty() || !DhtKeyOfPeerId(peer.peer_id) ||
        pp::amp::PeerIdFromMultiaddr(peer.multiaddr) != peer.peer_id) {
      continue;
    }
    if (std::any_of(out.begin(), out.end(), [&](const DhtCloserPeer& p) { return p.peer_id == peer.peer_id; })) {
      continue;
    }
    out.push_back(std::move(peer));
  }
  return out;
}

bool PeerRoutingRecordExpired(const PeerRoutingRecord& record, const int64_t now_seconds, const int64_t grace_seconds) {
  if (record.ttl_seconds <= 0 || record.issued_at <= 0) {
    return true;
  }
  // issued_at/ttl_seconds come off the wire (peer-controlled, see AmpDhtProtocol's inbound
  // "store"); an adversarial huge value must not overflow the sum and wrap into looking
  // non-expired — treat anything that would overflow as expired (the safe default).
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  if (record.issued_at > kMax - record.ttl_seconds) {
    return true;
  }
  const int64_t expiry = record.issued_at + record.ttl_seconds;
  if (expiry > kMax - grace_seconds) {
    return true;
  }
  return now_seconds > expiry + grace_seconds;
}

std::vector<std::string> PeerRoutingRecordRelays(const PeerRoutingRecord& record) {
  const pp::ExtArea::Entry* entry = record.ext.Find(kPeerRoutingExtRelays);
  if (!entry || entry->value.empty()) {
    return {};
  }
  const std::vector<uint8_t>& value = entry->value;
  std::vector<std::string> relays;
  size_t at = 1;
  for (size_t i = 0; i < value[0] && at < value.size(); ++i) {
    const size_t length = value[at++];
    if (at + length > value.size()) {
      break; // a truncated entry: keep what came before it
    }
    relays.emplace_back(value.begin() + static_cast<std::ptrdiff_t>(at),
                        value.begin() + static_cast<std::ptrdiff_t>(at + length));
    at += length;
  }
  return NamedRelays(relays, record.peer_id);
}

void SetPeerRoutingRecordRelays(PeerRoutingRecord& record, const std::vector<std::string>& relays) {
  const std::vector<std::string> kept = NamedRelays(relays, record.peer_id);
  std::vector<pp::ExtArea::Entry> entries;
  for (const pp::ExtArea::Entry& entry : record.ext.entries()) {
    if (entry.type != kPeerRoutingExtRelays) {
      entries.push_back(entry);
    }
  }
  if (!kept.empty()) {
    pp::ExtArea::Entry entry{kPeerRoutingExtRelays, {static_cast<uint8_t>(kept.size())}};
    for (const std::string& relay : kept) { // a PeerId is 46 bytes: within a u8 length
      entry.value.push_back(static_cast<uint8_t>(relay.size()));
      entry.value.insert(entry.value.end(), relay.begin(), relay.end());
    }
    entries.push_back(std::move(entry));
    std::sort(entries.begin(), entries.end(),
              [](const pp::ExtArea::Entry& a, const pp::ExtArea::Entry& b) { return a.type < b.type; });
  }
  // At most 189 bytes of a valid type, among entries that already made a valid area: FromEntries cannot refuse it.
  if (auto area = pp::ExtArea::FromEntries(std::move(entries))) {
    record.ext = std::move(*area);
  }
}

MeshDirectoryNode MeshDirectoryNodeFromDhtRecord(const PeerRoutingRecord& record) {
  MeshDirectoryNode node;
  node.peer_id = record.peer_id;
  node.multiaddrs = record.multiaddrs;
  node.relays = PeerRoutingRecordRelays(record);
  if (record.capabilities) {
    node.circuit_relay = record.capabilities->circuit_relay;
    node.media_relay = record.capabilities->media_relay;
  }
  return node;
}

std::vector<MeshDirectoryNode> MeshDirectoryNodesFromDhtRecords(const std::vector<PeerRoutingRecord>& records) {
  std::vector<MeshDirectoryNode> nodes;
  nodes.reserve(records.size());
  for (const PeerRoutingRecord& record : records) {
    if (record.peer_id.empty() || record.multiaddrs.empty()) {
      continue;
    }
    nodes.push_back(MeshDirectoryNodeFromDhtRecord(record));
  }
  return nodes;
}

} // namespace pp::mesh
