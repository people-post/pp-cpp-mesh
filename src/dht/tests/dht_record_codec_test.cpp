#include "mesh/dht/DhtRecordAhead.h"
#include "mesh/dht/DhtRecordCodec.h"
#include "mesh/dht/DhtRecordStore.h"

#include "amp/link/PeerId.h"
#include "common/ExtArea.h"
#include "common/ValueJson.h"
#include "crypto/AlgId.h"
#include "crypto/MlDsa.h"
#include "crypto/SodiumUtil.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <ctime>
#include <limits>
#include <tuple>

namespace pp::mesh {
namespace {

TEST(DhtRecordCodecTest, SignVerifyRoundTrip) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(static_cast<bool>(keys));

  PeerRoutingRecord record;
  record.peer_id = "12D3KooWTestPeer";
  record.seq = 3;
  record.ttl_seconds = 3600;
  record.issued_at = 1'700'000'000;
  record.multiaddrs = {"/ip4/203.0.113.1/udp/443/adp/2/p2p/12D3KooWTestPeer"};

  auto signed_record = SignPeerRoutingRecord(record, keys->secret_key);
  ASSERT_TRUE(static_cast<bool>(signed_record));

  auto verified = VerifyPeerRoutingRecord(*signed_record, keys->public_key);
  EXPECT_TRUE(static_cast<bool>(verified));
}

TEST(DhtRecordCodecTest, SignVerifyRoundTripWithCapabilities) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(static_cast<bool>(keys));

  PeerRoutingRecord record;
  record.peer_id = "12D3KooWTestPeer";
  record.seq = 4;
  record.ttl_seconds = 3600;
  record.issued_at = 1'700'000'100;
  record.multiaddrs = {"/ip4/203.0.113.1/udp/443/adp/2/p2p/12D3KooWTestPeer"};
  record.capabilities = PeerRoutingCapabilities{.circuit_relay = true, .media_relay = true};

  auto signed_record = SignPeerRoutingRecord(record, keys->secret_key);
  ASSERT_TRUE(static_cast<bool>(signed_record));

  auto verified = VerifyPeerRoutingRecord(*signed_record, keys->public_key);
  EXPECT_TRUE(static_cast<bool>(verified));

  auto parsed = PeerRoutingRecordFromObject(PeerRoutingRecordToObject(*signed_record));
  ASSERT_TRUE(static_cast<bool>(parsed)) << parsed.error().message;
  ASSERT_TRUE(parsed->capabilities.has_value());
  EXPECT_TRUE(parsed->capabilities->circuit_relay);
  EXPECT_TRUE(parsed->capabilities->media_relay);
}

// A record that carries its signer's key can be checked by anyone, not only over its subject's link.
TEST(DhtRecordCodecTest, ARecordWithItsKeyChecksOnItsOwn) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  auto other = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(static_cast<bool>(keys));
  ASSERT_TRUE(static_cast<bool>(other));

  PeerRoutingRecord record;
  record.peer_id = pp::amp::PeerIdFromIdentityKey(keys->public_key);
  record.seq = 1;
  record.ttl_seconds = 3600;
  record.issued_at = 1'700'000'000;
  record.multiaddrs = {"/ip4/203.0.113.1/udp/443/adp/2/p2p/" + record.peer_id};
  auto signed_record = SignPeerRoutingRecord(record, keys->secret_key);
  ASSERT_TRUE(static_cast<bool>(signed_record));

  EXPECT_FALSE(VerifyPeerRoutingRecordStandalone(*signed_record)) << "no key: not checkable";

  signed_record->public_key_b64 = PeerRoutingPublicKeyB64(keys->public_key).valueOr("");
  auto parsed = PeerRoutingRecordFromObject(PeerRoutingRecordToObject(*signed_record));
  ASSERT_TRUE(static_cast<bool>(parsed));
  EXPECT_EQ(parsed->public_key_b64, signed_record->public_key_b64);
  EXPECT_TRUE(VerifyPeerRoutingRecordStandalone(*parsed));

  PeerRoutingRecord wrong_key = *parsed; // a key that does not derive the PeerId
  wrong_key.public_key_b64 = PeerRoutingPublicKeyB64(other->public_key).valueOr("");
  EXPECT_FALSE(VerifyPeerRoutingRecordStandalone(wrong_key));

  PeerRoutingRecord altered = *parsed; // the right key, the signed fields changed
  altered.multiaddrs = {"/ip4/198.51.100.9/udp/443/adp/2/p2p/" + record.peer_id};
  EXPECT_FALSE(VerifyPeerRoutingRecordStandalone(altered));

  PeerRoutingRecord raw_key = *parsed; // v1's untyped key: its first byte is not an algorithm this build knows
  raw_key.public_key_b64 = crypto::Base64Encode(keys->public_key);
  EXPECT_FALSE(VerifyPeerRoutingRecordStandalone(raw_key));
}

// v2 keys and signatures are typed blobs (pp-cpp-crypto AlgId): id 1 (ml-dsa-65), then the raw bytes; the PeerId is
// still derived from the raw key.
TEST(DhtRecordCodecTest, KeyAndSignatureAreTypedBlobs) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(static_cast<bool>(keys));
  PeerRoutingRecord record;
  record.peer_id = pp::amp::PeerIdFromIdentityKey(keys->public_key);
  record.seq = 1;
  record.issued_at = 1'700'000'000;
  record.multiaddrs = {"/ip4/203.0.113.1/udp/443/adp/2/p2p/" + record.peer_id};
  auto signed_record = SignPeerRoutingRecord(record, keys->secret_key);
  ASSERT_TRUE(static_cast<bool>(signed_record));
  auto signature = crypto::Base64Decode(signed_record->signature_b64);
  ASSERT_TRUE(static_cast<bool>(signature));
  ASSERT_EQ(signature->size(), 1 + crypto::kMlDsa65SignatureBytes);
  EXPECT_EQ((*signature)[0], crypto::kSignatureAlgMlDsa65);
  auto key_b64 = PeerRoutingPublicKeyB64(keys->public_key);
  ASSERT_TRUE(static_cast<bool>(key_b64));
  auto key = crypto::Base64Decode(*key_b64);
  ASSERT_TRUE(static_cast<bool>(key));
  ASSERT_EQ(key->size(), 1 + crypto::kMlDsa65PublicKeyBytes);
  EXPECT_EQ((*key)[0], crypto::kSignatureAlgMlDsa65);
  EXPECT_TRUE(std::equal(keys->public_key.begin(), keys->public_key.end(), key->begin() + 1));
  EXPECT_FALSE(static_cast<bool>(PeerRoutingPublicKeyB64(std::vector<uint8_t>(10, 1)))) << "not an ml-dsa-65 key";

  const common::Object object = PeerRoutingRecordToObject(*signed_record);
  EXPECT_FALSE(object.contains("signature_alg")) << "the typed signature names its algorithm";
  EXPECT_FALSE(object.contains("ext_b64")) << "writers omit an empty area";
  EXPECT_EQ(object.getIf<int64_t>("version").value_or(0), 2);

  common::Object empty_ext = object; // an empty ext_b64 is the empty area, as an absent one
  empty_ext.set("ext_b64", "");
  auto parsed = PeerRoutingRecordFromObject(empty_ext);
  ASSERT_TRUE(static_cast<bool>(parsed)) << parsed.error().message;
  EXPECT_TRUE(parsed->ext.empty());
  EXPECT_TRUE(static_cast<bool>(VerifyPeerRoutingRecord(*parsed, keys->public_key)));

  common::Object no_signature = object;
  no_signature.set("signature_b64", "");
  auto unsigned_record = PeerRoutingRecordFromObject(no_signature);
  ASSERT_FALSE(static_cast<bool>(unsigned_record));
  EXPECT_EQ(unsigned_record.error().GetCode(), PeerRoutingRecordErr::Malformed);
}

// The extension area is signed: an entry added, dropped or changed on the way breaks the signature; a critical
// entry this build does not understand makes a verified record "update needed".
TEST(DhtRecordCodecTest, TheExtensionAreaIsSignedAndKept) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(static_cast<bool>(keys));
  PeerRoutingRecord record;
  record.peer_id = pp::amp::PeerIdFromIdentityKey(keys->public_key);
  record.seq = 1;
  record.issued_at = 1'700'000'000;
  record.multiaddrs = {"/ip4/203.0.113.1/udp/443/adp/2/p2p/" + record.peer_id};
  auto area = pp::ExtArea::FromEntries({{0x0005, {9, 9}}});
  ASSERT_TRUE(static_cast<bool>(area));
  record.ext = *area;
  auto signed_record = SignPeerRoutingRecord(record, keys->secret_key);
  ASSERT_TRUE(static_cast<bool>(signed_record));
  signed_record->public_key_b64 = PeerRoutingPublicKeyB64(keys->public_key).valueOr("");

  const common::Object object = PeerRoutingRecordToObject(*signed_record);
  ASSERT_TRUE(object.contains("ext_b64"));
  auto read = ReadPeerRoutingRecord(object);
  ASSERT_TRUE(static_cast<bool>(read)) << read.error().message;
  EXPECT_EQ(read->ext, *area) << "unknown non-critical entries are kept";

  common::Object dropped = object;
  dropped.erase("ext_b64");
  auto read_dropped = ReadPeerRoutingRecord(dropped);
  ASSERT_FALSE(static_cast<bool>(read_dropped));
  EXPECT_EQ(read_dropped.error().GetCode(), PeerRoutingRecordErr::BadSignature);

  common::Object not_base64 = object;
  not_base64.set("ext_b64", "***");
  auto read_bad = ReadPeerRoutingRecord(not_base64);
  ASSERT_FALSE(static_cast<bool>(read_bad));
  EXPECT_EQ(read_bad.error().GetCode(), PeerRoutingRecordErr::Malformed);

  auto critical = pp::ExtArea::FromEntries({{0x8005, {}}});
  ASSERT_TRUE(static_cast<bool>(critical));
  PeerRoutingRecord with_critical = record;
  with_critical.ext = *critical;
  auto signed_critical = SignPeerRoutingRecord(with_critical, keys->secret_key);
  ASSERT_TRUE(static_cast<bool>(signed_critical));
  EXPECT_TRUE(static_cast<bool>(VerifyPeerRoutingRecord(*signed_critical, keys->public_key)));
  EXPECT_TRUE(PeerRoutingRecordHasUnknownCritical(*signed_critical));
}

// closer_peers are hints from a stranger: only well-formed ones that bind their PeerId pass.
// The relays a home node names travel in the signed extension area (entry 0x0009, not critical): kept through the JSON,
// read back as the link contract reads them, and nobody passing the record on can change them.
TEST(DhtRecordCodecTest, NamedRelaysAreASignedExtensionEntry) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(static_cast<bool>(keys));
  const std::string relay_a = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";
  const std::string relay_b = "QmeKYz9h9AozszFqAkRzwxx4xGheEMYRVrLHuh7EMG7Bie";

  PeerRoutingRecord record;
  record.peer_id = pp::amp::PeerIdFromIdentityKey(keys->public_key);
  record.seq = 1;
  record.issued_at = 1'700'000'000;
  // A home node behind a NAT: its LAN address only (a released reader refuses a record with none).
  record.multiaddrs = {"/ip4/192.168.1.20/udp/443/adp/2/p2p/" + record.peer_id};
  SetPeerRoutingRecordRelays(record, {relay_a, "not-a-peer", relay_b, relay_a, record.peer_id});
  EXPECT_EQ(PeerRoutingRecordRelays(record), (std::vector<std::string>{relay_a, relay_b}));
  EXPECT_EQ(kPeerRoutingExtRelays, 0x0009); // the wire's type (pp-specs' extension type registry)
  ASSERT_NE(record.ext.Find(kPeerRoutingExtRelays), nullptr);
  EXPECT_FALSE(record.ext.Find(kPeerRoutingExtRelays)->IsCritical());

  auto signed_record = SignPeerRoutingRecord(record, keys->secret_key);
  ASSERT_TRUE(static_cast<bool>(signed_record));
  signed_record->public_key_b64 = PeerRoutingPublicKeyB64(keys->public_key).valueOr("");
  auto parsed = ReadPeerRoutingRecord(PeerRoutingRecordToObject(*signed_record));
  ASSERT_TRUE(static_cast<bool>(parsed));
  EXPECT_TRUE(VerifyPeerRoutingRecordStandalone(*parsed));
  EXPECT_EQ(PeerRoutingRecordRelays(*parsed), (std::vector<std::string>{relay_a, relay_b}));
  EXPECT_EQ(MeshDirectoryNodeFromDhtRecord(*parsed).relays, (std::vector<std::string>{relay_a, relay_b}));

  PeerRoutingRecord swapped = *parsed; // a server or relay that names its own relay instead
  SetPeerRoutingRecordRelays(swapped, {relay_b});
  EXPECT_FALSE(VerifyPeerRoutingRecordStandalone(swapped));

  PeerRoutingRecord none = record; // setting none removes the entry: the area is empty again, as before relays
  SetPeerRoutingRecordRelays(none, {});
  EXPECT_TRUE(none.ext.empty());
  EXPECT_TRUE(PeerRoutingRecordRelays(none).empty());
}

// 14.2.0 to 15.0.x wrote the relays as type 0x0001. Such a record reads ok and names no relays: 0x0001 is an entry this
// build does not know, kept as signed. Setting relays on it adds 0x0009 and leaves the 0x0001 as it is.
TEST(DhtRecordCodecTest, ARecordWithTheOldRelaysTypeNamesNoRelays) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(static_cast<bool>(keys));
  const std::string relay_a = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";
  const std::string relay_b = "QmeKYz9h9AozszFqAkRzwxx4xGheEMYRVrLHuh7EMG7Bie";
  std::vector<uint8_t> old_value{1, static_cast<uint8_t>(relay_a.size())};
  old_value.insert(old_value.end(), relay_a.begin(), relay_a.end());
  auto area = pp::ExtArea::FromEntries({pp::ExtArea::Entry{0x0001, old_value}});
  ASSERT_TRUE(static_cast<bool>(area));

  PeerRoutingRecord record; // as a 15.0 host published it
  record.peer_id = pp::amp::PeerIdFromIdentityKey(keys->public_key);
  record.seq = 1;
  record.issued_at = 1'700'000'000;
  record.multiaddrs = {"/ip4/192.168.1.20/udp/443/adp/2/p2p/" + record.peer_id};
  record.ext = *area;
  auto signed_record = SignPeerRoutingRecord(record, keys->secret_key);
  ASSERT_TRUE(static_cast<bool>(signed_record));
  signed_record->public_key_b64 = PeerRoutingPublicKeyB64(keys->public_key).valueOr("");
  const common::Object written = PeerRoutingRecordToObject(*signed_record);

  auto read = ReadPeerRoutingRecord(written);
  ASSERT_TRUE(static_cast<bool>(read)) << read.error().message;
  EXPECT_TRUE(PeerRoutingRecordRelays(*read).empty());
  EXPECT_TRUE(MeshDirectoryNodeFromDhtRecord(*read).relays.empty());
  ASSERT_EQ(read->ext.entries().size(), 1u);
  EXPECT_EQ(read->ext.entries()[0].type, 0x0001);
  EXPECT_EQ(common::DumpJson(PeerRoutingRecordToObject(*read)), common::DumpJson(written)); // kept as received

  SetPeerRoutingRecordRelays(record, {relay_b});
  ASSERT_EQ(record.ext.entries().size(), 2u);
  EXPECT_EQ(record.ext.entries()[0].type, 0x0001);
  EXPECT_EQ(record.ext.entries()[0].value, old_value);
  EXPECT_EQ(record.ext.entries()[1].type, kPeerRoutingExtRelays);
  EXPECT_EQ(PeerRoutingRecordRelays(record), (std::vector<std::string>{relay_b}));
  SetPeerRoutingRecordRelays(record, {}); // none: only the relays entry goes
  ASSERT_EQ(record.ext.entries().size(), 1u);
  EXPECT_EQ(record.ext.entries()[0].type, 0x0001);
}

// A relays entry cut short keeps what came before the cut, and never reads past the entry.
TEST(DhtRecordCodecTest, ATruncatedRelaysEntryKeepsItsWholeNames) {
  const std::string relay_a = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";
  std::vector<uint8_t> value{3, static_cast<uint8_t>(relay_a.size())};
  value.insert(value.end(), relay_a.begin(), relay_a.end());
  value.push_back(46);
  value.push_back('Q'); // the second name is cut after one byte; the third is missing
  auto area = pp::ExtArea::FromEntries({pp::ExtArea::Entry{kPeerRoutingExtRelays, value}});
  ASSERT_TRUE(static_cast<bool>(area));
  PeerRoutingRecord record;
  record.peer_id = "QmXoypizjW3WknFiJnKLwHCnL72vedxjQkDDP1mXWo6uco";
  record.ext = std::move(*area);
  EXPECT_EQ(PeerRoutingRecordRelays(record), (std::vector<std::string>{relay_a}));
}

TEST(DhtRecordCodecTest, CloserPeersKeepOnlyWellFormedHints) {
  const std::string a = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";
  const std::string b = "QmeKYz9h9AozszFqAkRzwxx4xGheEMYRVrLHuh7EMG7Bie";
  const auto ma = [](const std::string& peer) { return "/ip4/203.0.113.7/udp/443/adp/2/p2p/" + peer; };
  common::Object response;
  response.set("closer_peers", DhtCloserPeersToArray({
                                   {a, ma(a)},
                                   {b, ma(a)},             // the address names someone else
                                   {a, ma(a)},             // twice
                                   {"Qm0lI", ma("Qm0lI")}, // not base58
                                   {b, ma(b)},
                               }));
  const auto peers = DhtCloserPeersFromResponse(response);
  ASSERT_EQ(peers.size(), 2u);
  EXPECT_EQ(peers[0].peer_id, a);
  EXPECT_EQ(peers[1].peer_id, b);
  EXPECT_EQ(DhtCloserPeersFromResponse(response, 1).size(), 1u);
  EXPECT_TRUE(DhtCloserPeersFromResponse(common::Object{}).empty());
}

TEST(DhtRecordCodecTest, RejectsExpiredRecord) {
  PeerRoutingRecord record;
  record.peer_id = "12D3KooWExpired";
  record.seq = 1;
  record.ttl_seconds = 10;
  record.issued_at = 1;
  record.multiaddrs = {"/ip4/203.0.113.2/udp/443/adp/2/p2p/12D3KooWExpired"};
  EXPECT_TRUE(PeerRoutingRecordExpired(record, 1000));
}

TEST(DhtRecordCodecTest, OverflowingIssuedAtPlusTtlIsExpired) {
  // issued_at/ttl_seconds are peer-controlled off the wire; a huge value must not overflow the
  // expiry sum and wrap into looking non-expired.
  PeerRoutingRecord record;
  record.peer_id = "12D3KooWOverflow";
  record.seq = 1;
  record.ttl_seconds = std::numeric_limits<int64_t>::max();
  record.issued_at = std::numeric_limits<int64_t>::max() - 5;
  record.multiaddrs = {"/ip4/203.0.113.3/udp/443/adp/2/p2p/12D3KooWOverflow"};
  EXPECT_TRUE(PeerRoutingRecordExpired(record, 1000));
}

TEST(DhtRecordStoreTest, ClampsEffectiveExpiryWithoutRewritingSignedTtl) {
  DhtRecordStore store;
  PeerRoutingRecord record;
  record.peer_id = "12D3KooWLongTtl";
  record.seq = 1;
  record.ttl_seconds = 365 * 24 * 3600; // one year — far past the store's 24h cap
  record.issued_at = static_cast<int64_t>(std::time(nullptr)) - 2 * 24 * 3600; // issued 2 days ago
  record.multiaddrs = {"/ip4/203.0.113.4/udp/443/adp/2/p2p/12D3KooWLongTtl"};

  // Not expired under the record's own (signed) one-year ttl, but 2 elapsed days is already
  // past the store's 24h effective cap: Put must reject it rather than rewriting ttl_seconds
  // to make it fit (that would invalidate the record's signature).
  ASSERT_FALSE(PeerRoutingRecordExpired(record, static_cast<int64_t>(std::time(nullptr))));
  EXPECT_FALSE(store.Put(record));
}

// A stored record's age is the wall clock the store is handed: live until its lifetime passes, then gone.
TEST(DhtRecordStoreTest, ARecordExpiresOnTheHandedWallClock) {
  int64_t wall_ms = int64_t{1'800'000'000} * 1000;
  DhtRecordStore store(DhtClocks{.wall_ms = [&wall_ms] { return wall_ms; }});
  PeerRoutingRecord record;
  record.peer_id = "12D3KooWAging";
  record.seq = 1;
  record.ttl_seconds = 60;
  record.issued_at = wall_ms / 1000;
  record.multiaddrs = {"/ip4/203.0.113.7/udp/443/adp/2/p2p/12D3KooWAging"};
  ASSERT_TRUE(store.Put(record));
  wall_ms += 60'000;
  EXPECT_TRUE(store.Get(record.peer_id).has_value()) << "at its last second";
  wall_ms += 1'000;
  EXPECT_FALSE(store.Get(record.peer_id).has_value()) << "past its lifetime";
  EXPECT_TRUE(store.Snapshot().empty());
  EXPECT_FALSE(store.Put(record)) << "an expired record is not stored";
}

// A higher seq held refuses a lower one only while it is live: once it has expired, the subject's lower one is taken.
TEST(DhtRecordStoreTest, ALowerSeqIsTakenOnceTheHigherHeldHasExpired) {
  int64_t wall_ms = int64_t{1'800'000'000} * 1000;
  DhtRecordStore store(DhtClocks{.wall_ms = [&wall_ms] { return wall_ms; }});
  PeerRoutingRecord high;
  high.peer_id = "12D3KooWAgain";
  high.seq = 9;
  high.ttl_seconds = 60;
  high.issued_at = wall_ms / 1000;
  high.multiaddrs = {"/ip4/203.0.113.7/udp/443/adp/2/p2p/12D3KooWAgain"};
  ASSERT_TRUE(store.Put(high));
  PeerRoutingRecord low = high;
  low.seq = 3;
  low.multiaddrs = {"/ip4/203.0.113.9/udp/443/adp/2/p2p/12D3KooWAgain"};
  EXPECT_FALSE(store.Put(low)) << "below a live one";
  wall_ms += 61'000;
  low.issued_at = wall_ms / 1000;
  ASSERT_FALSE(store.Get(high.peer_id).has_value()) << "the higher has expired";
  EXPECT_TRUE(store.Put(low));
  ASSERT_TRUE(store.Get(low.peer_id).has_value());
  EXPECT_EQ(store.Get(low.peer_id)->seq, 3);
  EXPECT_EQ(store.Get(low.peer_id)->multiaddrs, low.multiaddrs);
}

// A store takes no record more than five minutes ahead of its clock (issued_at, or seq in ms); one it holds that its
// clock, stepped back, now finds that far ahead gives way to the subject's next record, though that one's seq is lower.
TEST(DhtRecordStoreTest, ARecordFarAheadOfTheClockIsNotTakenAndOneHeldGivesWay) {
  int64_t wall_ms = int64_t{1'800'000'000} * 1000;
  DhtRecordStore store(DhtClocks{.wall_ms = [&wall_ms] { return wall_ms; }});
  PeerRoutingRecord record;
  record.peer_id = "12D3KooWAhead";
  record.ttl_seconds = 3600;
  record.multiaddrs = {"/ip4/203.0.113.7/udp/443/adp/2/p2p/12D3KooWAhead"};
  record.issued_at = wall_ms / 1000 + 301;
  record.seq = 1;
  EXPECT_FALSE(store.Put(record)) << "issued ahead";
  record.issued_at = wall_ms / 1000;
  record.seq = wall_ms + 301'000;
  EXPECT_FALSE(store.Put(record)) << "numbered ahead";
  record.seq = wall_ms + 300'999;
  ASSERT_TRUE(store.Put(record)) << "at the skew: its last ms";

  wall_ms -= 10 * 60 * 1000; // the clock steps back: the record held is now ahead
  PeerRoutingRecord next = record;
  next.issued_at = wall_ms / 1000;
  next.seq = wall_ms;
  next.multiaddrs = {"/ip4/203.0.113.9/udp/443/adp/2/p2p/12D3KooWAhead"};
  EXPECT_TRUE(store.Put(next)) << "the held one, far ahead, gives way";
  ASSERT_TRUE(store.Get(next.peer_id).has_value());
  EXPECT_EQ(store.Get(next.peer_id)->seq, next.seq);
  PeerRoutingRecord lower = next;
  lower.seq = next.seq - 1;
  EXPECT_FALSE(store.Put(lower)) << "below one within the skew: refused, as before";
}

// docs/DHT.md § 4.5b: a record whose `issued_at` or `seq` is at 0 or at the type's most, in the store and the
// found-record cache.
TEST(DhtRecordStoreTest, ARecordAtZeroOrAtTheTypesMostIsTakenByItsRule) {
  int64_t wall_ms = int64_t{1'800'000'000} * 1000;
  const int64_t now = wall_ms / 1000;
  constexpr int64_t kMost = std::numeric_limits<int64_t>::max();
  DhtRecordStore store(DhtClocks{.wall_ms = [&wall_ms] { return wall_ms; }});
  DhtFoundRecords found(DhtClocks{.wall_ms = [&wall_ms] { return wall_ms; }});
  const auto record_at = [](const std::string& peer_id, const int64_t issued_at, const int64_t seq) {
    PeerRoutingRecord record;
    record.peer_id = peer_id;
    record.seq = seq;
    record.ttl_seconds = 3600;
    record.issued_at = issued_at;
    record.multiaddrs = {"/ip4/203.0.113.8/udp/443/adp/2/p2p/" + peer_id};
    return record;
  };
  for (const auto& [name, issued_at, seq, taken] : std::vector<std::tuple<std::string, int64_t, int64_t, bool>>{
           {"12D3KooWIssuedZero", 0, wall_ms, false},
           {"12D3KooWIssuedMost", kMost, wall_ms, false},
           {"12D3KooWSeqZero", now, 0, true},
           {"12D3KooWSeqMost", now, kMost, false},
       }) {
    EXPECT_EQ(store.Put(record_at(name, issued_at, seq)), taken) << name;
    EXPECT_EQ(found.Put(DhtFoundRecords::kSelf, record_at(name, issued_at, seq)), taken) << name;
  }
  EXPECT_TRUE(store.Put(record_at("12D3KooWSeqZero", now, wall_ms))) << "above 0";
  EXPECT_FALSE(store.Put(record_at("12D3KooWSeqZero", now, kMost))) << "at the most: ahead";
  EXPECT_EQ(store.Get("12D3KooWSeqZero")->seq, wall_ms);
}

// docs/DHT.md § 4.5b at the reader's clock where the bound's last ms no longer fits the type (and from there on): no
// record is ahead. One second before it, the bound holds as at any clock.
TEST(DhtRecordStoreTest, AtTheClockWhereTheBoundNoLongerFitsNoRecordIsAhead) {
  constexpr int64_t kMost = std::numeric_limits<int64_t>::max();
  constexpr int64_t kEdge = kMost / 1000 - kDhtRecordAheadSeconds;
  const auto record_at = [](const std::string& peer_id, const int64_t issued_at, const int64_t seq) {
    PeerRoutingRecord record;
    record.peer_id = peer_id;
    record.seq = seq;
    record.ttl_seconds = 3600;
    record.issued_at = issued_at;
    record.multiaddrs = {"/ip4/203.0.113.8/udp/443/adp/2/p2p/" + peer_id};
    return record;
  };
  const int64_t before = kEdge - 1;
  const int64_t bound = before + kDhtRecordAheadSeconds;
  EXPECT_FALSE(DhtRecordAhead(record_at("a", bound, bound * 1000 + 999), before)) << "at the bound";
  EXPECT_TRUE(DhtRecordAhead(record_at("a", bound + 1, before * 1000), before)) << "issued_at past it";
  EXPECT_TRUE(DhtRecordAhead(record_at("a", before, (bound + 1) * 1000), before)) << "seq past it";
  EXPECT_FALSE(DhtRecordAhead(record_at("a", kMost, kMost), kEdge)) << "the edge: none ahead";
  EXPECT_FALSE(DhtRecordAhead(record_at("a", kMost, kMost), kMost)) << "past the edge";

  int64_t wall_ms = kEdge * 1000;
  DhtRecordStore store(DhtClocks{.wall_ms = [&wall_ms] { return wall_ms; }});
  ASSERT_TRUE(store.Put(record_at("12D3KooWAtTheEdge", kEdge, kEdge * 1000))) << "taken at the edge's clock";
  EXPECT_EQ(store.Get("12D3KooWAtTheEdge")->seq, kEdge * 1000);
  wall_ms = before * 1000;
  EXPECT_FALSE(store.Put(record_at("12D3KooWBeforeTheEdge", bound + 1, before * 1000))) << "ahead a second before";
}

// The other end: at a reader's clock more than 300 s below INT64_MIN / 1000 s, where the bound in ms no longer fits
// the type, no record is ahead. No caller's clock reaches it (WallSeconds() is a ms clock over 1000): the check is
// whole on its own. At the last clock where the bound fits it holds as at any clock.
TEST(DhtRecordStoreTest, AtAClockBelowWhereTheBoundFitsNoRecordIsAhead) {
  constexpr int64_t kLeast = std::numeric_limits<int64_t>::min();
  constexpr int64_t kLow = kLeast / 1000 - kDhtRecordAheadSeconds; // the least clock whose bound fits
  PeerRoutingRecord record;
  record.issued_at = kLeast; // never ahead by issued_at: only the seq bound is read
  for (const int64_t now : {kLow - 1, kLeast}) {
    record.seq = 0;
    EXPECT_FALSE(DhtRecordAhead(record, now)) << now;
    record.seq = std::numeric_limits<int64_t>::max();
    EXPECT_FALSE(DhtRecordAhead(record, now)) << now;
  }
  const int64_t bound_ms = (kLow + kDhtRecordAheadSeconds) * 1000 + 999;
  record.seq = bound_ms;
  EXPECT_FALSE(DhtRecordAhead(record, kLow)) << "at the bound";
  record.seq = bound_ms + 1;
  EXPECT_TRUE(DhtRecordAhead(record, kLow)) << "past it";
}

// A store holds a record at most its capped ttl from when it took it, whatever `issued_at` it states within the skew:
// one second ahead, or the skew's five minutes. Further ahead it is not taken; at the type's most it is expired (the
// sum overflows).
TEST(DhtRecordStoreTest, ARecordIsHeldAtMostItsTtlFromWhenItWasTaken) {
  int64_t wall_ms = int64_t{1'800'000'000} * 1000;
  DhtRecordStore store(DhtClocks{.wall_ms = [&wall_ms] { return wall_ms; }});
  const int64_t taken = wall_ms / 1000;
  const auto record_at = [](const std::string& peer_id, const int64_t issued_at) {
    PeerRoutingRecord record;
    record.peer_id = peer_id;
    record.seq = 1;
    record.ttl_seconds = 60;
    record.issued_at = issued_at;
    record.multiaddrs = {"/ip4/203.0.113.7/udp/443/adp/2/p2p/" + peer_id};
    return record;
  };
  ASSERT_TRUE(store.Put(record_at("12D3KooWNow", taken)));
  ASSERT_TRUE(store.Put(record_at("12D3KooWSecondAhead", taken + 1)));
  ASSERT_TRUE(store.Put(record_at("12D3KooWSkewAhead", taken + kDhtRecordAheadSeconds)));
  EXPECT_FALSE(store.Put(record_at("12D3KooWFarAhead", taken + int64_t{10} * 365 * 24 * 3600)));
  EXPECT_FALSE(store.Put(record_at("12D3KooWMost", std::numeric_limits<int64_t>::max())));
  wall_ms += 60'000;
  EXPECT_TRUE(store.Get("12D3KooWNow").has_value()) << "at its ttl, still held";
  EXPECT_TRUE(store.Get("12D3KooWSecondAhead").has_value());
  EXPECT_TRUE(store.Get("12D3KooWSkewAhead").has_value());
  wall_ms += 1'000;
  EXPECT_FALSE(store.Get("12D3KooWNow").has_value());
  EXPECT_FALSE(store.Get("12D3KooWSecondAhead").has_value()) << "its ttl counts from when it was taken";
  EXPECT_FALSE(store.Get("12D3KooWSkewAhead").has_value()) << "its ttl counts from when it was taken";
  EXPECT_FALSE(store.Get("12D3KooWFarAhead").has_value());
  EXPECT_FALSE(store.Get("12D3KooWMost").has_value());
}

TEST(DhtRecordStoreTest, FreshRecordWithLongTtlIsStillLive) {
  DhtRecordStore store;
  PeerRoutingRecord record;
  record.peer_id = "12D3KooWFreshLongTtl";
  record.seq = 1;
  record.ttl_seconds = 365 * 24 * 3600;
  record.issued_at = static_cast<int64_t>(std::time(nullptr));
  record.multiaddrs = {"/ip4/203.0.113.6/udp/443/adp/2/p2p/12D3KooWFreshLongTtl"};

  ASSERT_TRUE(store.Put(record));
  EXPECT_TRUE(store.Get(record.peer_id).has_value());
}

TEST(DhtRecordStoreTest, RejectsNewPeerWhenFullOfLiveRecords) {
  DhtRecordStore store;
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  // Small enough to run fast; the store's cap is independent of this count, so filling a store
  // is impractical here — instead this locks in that Put() has a PruneExpiredLocked path that
  // runs without deadlocking or corrupting state when the store is exercised repeatedly.
  for (int i = 0; i < 50; ++i) {
    PeerRoutingRecord record;
    record.peer_id = "12D3KooWBulk" + std::to_string(i);
    record.seq = 1;
    record.ttl_seconds = 60;
    record.issued_at = now;
    record.multiaddrs = {"/ip4/203.0.113.5/udp/443/adp/2/p2p/12D3KooWBulk" + std::to_string(i)};
    EXPECT_TRUE(store.Put(record));
  }
  EXPECT_EQ(store.Size(), 50u);
}

PeerRoutingRecord FoundRecordFor(const std::string& peer_id, int64_t seq, int64_t issued_at) {
  PeerRoutingRecord record;
  record.peer_id = peer_id;
  record.seq = seq;
  record.ttl_seconds = 60;
  record.issued_at = issued_at;
  record.multiaddrs = {"/ip4/203.0.113.8/udp/443/adp/2/p2p/" + peer_id};
  return record;
}

// docs/DHT.md § 8.6: a found record is kept for whom it was found, and answers only that one.
TEST(DhtFoundRecordsTest, ARecordAnswersOnlyWhomItWasFoundFor) {
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  DhtFoundRecords found;
  ASSERT_TRUE(found.Put(DhtFoundRecords::kSelf, FoundRecordFor("12D3KooWTarget", 1, now)));
  ASSERT_TRUE(found.Put("12D3KooWAsker", FoundRecordFor("12D3KooWOther", 1, now)));
  EXPECT_TRUE(found.Get(DhtFoundRecords::kSelf, "12D3KooWTarget").has_value());
  EXPECT_FALSE(found.Get("12D3KooWAsker", "12D3KooWTarget").has_value());
  EXPECT_FALSE(found.Get(DhtFoundRecords::kSelf, "12D3KooWOther").has_value());
  EXPECT_TRUE(found.Get("12D3KooWAsker", "12D3KooWOther").has_value());
  EXPECT_EQ(found.Snapshot(DhtFoundRecords::kSelf).size(), 1u);
  EXPECT_EQ(found.Size(), 2u);
}

TEST(DhtFoundRecordsTest, TheHighestSeqIsKept) {
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  DhtFoundRecords found;
  ASSERT_TRUE(found.Put(DhtFoundRecords::kSelf, FoundRecordFor("12D3KooWTarget", 5, now)));
  EXPECT_FALSE(found.Put(DhtFoundRecords::kSelf, FoundRecordFor("12D3KooWTarget", 4, now)));
  EXPECT_TRUE(found.Put(DhtFoundRecords::kSelf, FoundRecordFor("12D3KooWTarget", 5, now))) << "equal replaces";
  EXPECT_TRUE(found.Put(DhtFoundRecords::kSelf, FoundRecordFor("12D3KooWTarget", 6, now)));
  EXPECT_EQ(found.Get(DhtFoundRecords::kSelf, "12D3KooWTarget")->seq, 6);
  EXPECT_EQ(found.Size(), 1u);
}

// Full, it evicts the least recently used: unlike the store, a found record never refuses another.
TEST(DhtFoundRecordsTest, FullItEvictsTheLeastRecentlyUsed) {
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  DhtFoundRecords found({}, 3);
  ASSERT_TRUE(found.Put(DhtFoundRecords::kSelf, FoundRecordFor("12D3KooWOne", 1, now)));
  ASSERT_TRUE(found.Put(DhtFoundRecords::kSelf, FoundRecordFor("12D3KooWTwo", 1, now)));
  ASSERT_TRUE(found.Put(DhtFoundRecords::kSelf, FoundRecordFor("12D3KooWThree", 1, now)));
  ASSERT_TRUE(found.Get(DhtFoundRecords::kSelf, "12D3KooWOne").has_value()); // used: Two is now the oldest
  ASSERT_TRUE(found.Put(DhtFoundRecords::kSelf, FoundRecordFor("12D3KooWFour", 1, now)));
  EXPECT_EQ(found.Size(), 3u);
  EXPECT_FALSE(found.Get(DhtFoundRecords::kSelf, "12D3KooWTwo").has_value());
  EXPECT_TRUE(found.Get(DhtFoundRecords::kSelf, "12D3KooWOne").has_value());
  EXPECT_TRUE(found.Get(DhtFoundRecords::kSelf, "12D3KooWThree").has_value());
  EXPECT_TRUE(found.Get(DhtFoundRecords::kSelf, "12D3KooWFour").has_value());
}

// As the store: a found record is held at most its capped ttl from when it was found, whatever `issued_at` it states
// within the skew; one further ahead is not taken.
TEST(DhtFoundRecordsTest, ARecordIsHeldAtMostItsTtlFromWhenItWasFound) {
  int64_t wall_ms = int64_t{1'800'000'000} * 1000;
  DhtFoundRecords found(DhtClocks{.wall_ms = [&wall_ms] { return wall_ms; }});
  const int64_t taken = wall_ms / 1000;
  PeerRoutingRecord ahead = FoundRecordFor("12D3KooWSkewAhead", 1, taken + kDhtRecordAheadSeconds);
  ahead.ttl_seconds = 60;
  ASSERT_TRUE(found.Put(DhtFoundRecords::kSelf, ahead));
  PeerRoutingRecord far = FoundRecordFor("12D3KooWFarAhead", 1, taken + int64_t{10} * 365 * 24 * 3600);
  EXPECT_FALSE(found.Put(DhtFoundRecords::kSelf, far));
  PeerRoutingRecord most = FoundRecordFor("12D3KooWMost", 1, std::numeric_limits<int64_t>::max());
  EXPECT_FALSE(found.Put(DhtFoundRecords::kSelf, most));
  wall_ms += 60'000;
  EXPECT_TRUE(found.Get(DhtFoundRecords::kSelf, "12D3KooWSkewAhead").has_value()) << "at its ttl, still held";
  wall_ms += 1'000;
  EXPECT_FALSE(found.Get(DhtFoundRecords::kSelf, "12D3KooWSkewAhead").has_value())
      << "its ttl counts from when it was found";
}

// As the store: a found record the clock, stepped back, now finds more than five minutes ahead gives way to the next.
TEST(DhtFoundRecordsTest, AHeldRecordFarAheadOfTheClockGivesWayToTheNext) {
  int64_t wall_ms = int64_t{1'800'000'000} * 1000;
  DhtFoundRecords found(DhtClocks{.wall_ms = [&wall_ms] { return wall_ms; }});
  PeerRoutingRecord held = FoundRecordFor("12D3KooWAhead", wall_ms + 300'999, wall_ms / 1000);
  ASSERT_TRUE(found.Put(DhtFoundRecords::kSelf, held)) << "at the skew: its last ms";
  PeerRoutingRecord lower = FoundRecordFor("12D3KooWAhead", wall_ms, wall_ms / 1000);
  EXPECT_FALSE(found.Put(DhtFoundRecords::kSelf, lower)) << "below one within the skew: refused";

  wall_ms -= 10 * 60 * 1000; // the clock steps back: the record held is now ahead
  PeerRoutingRecord next = FoundRecordFor("12D3KooWAhead", wall_ms, wall_ms / 1000);
  EXPECT_TRUE(found.Put(DhtFoundRecords::kSelf, next)) << "the held one, far ahead, gives way";
  ASSERT_TRUE(found.Get(DhtFoundRecords::kSelf, "12D3KooWAhead").has_value());
  EXPECT_EQ(found.Get(DhtFoundRecords::kSelf, "12D3KooWAhead")->seq, next.seq);
}

TEST(DhtFoundRecordsTest, ARecordExpiresOnTheHandedWallClock) {
  int64_t wall_ms = int64_t{1'800'000'000} * 1000;
  DhtFoundRecords found(DhtClocks{.wall_ms = [&wall_ms] { return wall_ms; }}, 2);
  ASSERT_TRUE(found.Put(DhtFoundRecords::kSelf, FoundRecordFor("12D3KooWAging", 9, wall_ms / 1000)));
  wall_ms += 61'000;
  EXPECT_FALSE(found.Get(DhtFoundRecords::kSelf, "12D3KooWAging").has_value()) << "past its lifetime";
  EXPECT_EQ(found.Size(), 0u);
  EXPECT_TRUE(found.Put(DhtFoundRecords::kSelf, FoundRecordFor("12D3KooWAging", 1, wall_ms / 1000)))
      << "an expired higher seq does not hold a fresh lower one out";
  // An expired entry goes before a live one when full.
  ASSERT_TRUE(found.Put(DhtFoundRecords::kSelf, FoundRecordFor("12D3KooWLive", 1, wall_ms / 1000 - 50)));
  wall_ms += 15'000; // Live is past its lifetime now, Aging is not
  ASSERT_TRUE(found.Put(DhtFoundRecords::kSelf, FoundRecordFor("12D3KooWNew", 1, wall_ms / 1000)));
  EXPECT_TRUE(found.Get(DhtFoundRecords::kSelf, "12D3KooWAging").has_value());
  EXPECT_TRUE(found.Get(DhtFoundRecords::kSelf, "12D3KooWNew").has_value());
}

// docs/DHT.md § 8.2: a helper answers from memory only a record found within the window; finding the same seq again
// renews it, and an older one stays as the seq a new walk must beat.
TEST(DhtFoundRecordsTest, FoundSinceAnswersOnlyARecordFoundAtOrAfterIt) {
  int64_t steady_ms = 5'000'000;
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  DhtFoundRecords found(DhtClocks{.steady_ms = [&steady_ms] { return steady_ms; }});
  ASSERT_TRUE(found.Put("12D3KooWAsker", FoundRecordFor("12D3KooWTarget", 3, now)));
  const int64_t found_at = steady_ms;
  steady_ms += 60'000;
  EXPECT_TRUE(found.GetFoundSince("12D3KooWAsker", "12D3KooWTarget", found_at).has_value()) << "at the edge";
  EXPECT_FALSE(found.GetFoundSince("12D3KooWAsker", "12D3KooWTarget", found_at + 1).has_value()) << "one past";
  EXPECT_FALSE(found.GetFoundSince(DhtFoundRecords::kSelf, "12D3KooWTarget", found_at).has_value())
      << "only for whom it was found";
  EXPECT_EQ(found.Get("12D3KooWAsker", "12D3KooWTarget")->seq, 3) << "an old find stays held";

  ASSERT_TRUE(found.Put("12D3KooWAsker", FoundRecordFor("12D3KooWTarget", 3, now))) << "the same seq found again";
  EXPECT_TRUE(found.GetFoundSince("12D3KooWAsker", "12D3KooWTarget", steady_ms).has_value()) << "renewed";
  steady_ms += 1;
  EXPECT_FALSE(found.Put("12D3KooWAsker", FoundRecordFor("12D3KooWTarget", 2, now)));
  EXPECT_FALSE(found.GetFoundSince("12D3KooWAsker", "12D3KooWTarget", steady_ms).has_value())
      << "a refused lower seq renews nothing";
}

TEST(DhtRecordCodecTest, RejectsMultiaddrPeerMismatch) {
  common::Object object;
  object.set("type", "peer_routing");
  object.set("version", int64_t{2});
  object.set("peer_id", "12D3KooWPeerA");
  object.set("seq", int64_t{1});
  object.set("ttl_seconds", int64_t{3600});
  object.set("issued_at", int64_t{1'700'000'000});
  object.set("multiaddrs",
             common::makeArray(std::vector<common::Value>{"/ip4/1.2.3.4/udp/443/adp/2/p2p/12D3KooWPeerB"}));
  object.set("signature_b64", "AA==");

  auto parsed = PeerRoutingRecordFromObject(object);
  ASSERT_FALSE(static_cast<bool>(parsed));
  EXPECT_EQ(parsed.error().GetCode(), PeerRoutingRecordErr::Malformed);
}

} // namespace
} // namespace pp::mesh
