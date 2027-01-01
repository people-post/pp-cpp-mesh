// Release compatibility (docs/DHT.md § 4.5, § 4.5a, § 4.5b) for /pp-mesh/dht/1.0.0 and its
// PeerRoutingRecord: a v9.0.0 request (`version`:1) is served exactly as before; a version mismatch is a refusal that
// names the versions served, which the client reads as VersionMismatch. The record is v2 since the release-1 cutover,
// its floor: a v1 record (older) and a newer one, an unknown algorithm or an unknown critical extension (update needed)
// are skipped and never counted against the peer that served them, and a STORE of one is refused `bad_version`; a
// publish every peer refused backs off instead of retrying every 10 s.

#include "mesh/dht/AmpDhtProtocol.h"
#include "mesh/dht/DhtRecordCodec.h"
#include "mesh/dht/DhtRecordAhead.h"

#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/PeerId.h"
#include "common/ExtArea.h"
#include "common/SettledWait.h"
#include "common/ValueJson.h"
#include "crypto/MlDsa.h"
#include "crypto/SodiumUtil.h"
#include "mesh/l4/shared/WireVersion.h"
#include "mesh/testing/mesh_test_harness.h"
#include "mesh/testing/raw_json_exchange.h"

#include <gtest/gtest.h>

#include <ctime>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace pp::mesh {
namespace {

common::Object Parse(const std::string& json) {
  auto root = common::TryParseObject(json);
  EXPECT_TRUE(root.has_value()) << json;
  return root ? *root : common::Object{};
}

PeerRoutingRecord SignedRecord(const std::string& peer_id, const std::string& multiaddr,
                               const pp::amp::MshIdentity& identity, const ExtArea& ext = {}) {
  PeerRoutingRecord record;
  record.peer_id = peer_id;
  record.seq = 1;
  record.ttl_seconds = 3600;
  record.issued_at = static_cast<int64_t>(std::time(nullptr));
  record.multiaddrs = {multiaddr};
  record.ext = ext;
  auto signed_record = SignPeerRoutingRecord(record, identity.ml_dsa_secret_key);
  EXPECT_TRUE(static_cast<bool>(signed_record));
  signed_record->public_key_b64 = PeerRoutingPublicKeyB64(identity.ml_dsa_public_key).valueOr("");
  return *signed_record;
}

ExtArea CriticalArea() {
  auto area = ExtArea::FromEntries({{0x8001, {0xaa, 0xbb}}});
  EXPECT_TRUE(static_cast<bool>(area));
  return area ? *area : ExtArea{};
}

/** A typed blob in base64 with its algorithm id byte replaced. */
std::string WithAlgId(const std::string& typed_b64, const uint8_t id) {
  auto bytes = crypto::Base64Decode(typed_b64);
  if (!bytes || bytes->empty()) {
    ADD_FAILURE() << "not a typed blob";
    return typed_b64;
  }
  (*bytes)[0] = id;
  return crypto::Base64Encode(*bytes);
}

// ---- the record ----

TEST(DhtRecordVersionTest, AV2RecordIsSupportedAV1IsOlderAndOthersAreUpdateNeeded) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(static_cast<bool>(keys));
  PeerRoutingRecord record;
  record.peer_id = "12D3KooWTestPeer";
  record.seq = 1;
  record.ttl_seconds = 3600;
  record.issued_at = 1'700'000'000;
  record.multiaddrs = {"/ip4/203.0.113.1/udp/443/adp/2/p2p/12D3KooWTestPeer"};
  auto signed_record = SignPeerRoutingRecord(record, keys->secret_key);
  ASSERT_TRUE(static_cast<bool>(signed_record));
  const common::Object v2 = PeerRoutingRecordToObject(*signed_record);
  EXPECT_EQ(v2.getIf<int64_t>("version").value_or(0), 2);
  EXPECT_EQ(PeerRoutingRecordSupportOf(v2), PeerRoutingRecordSupport::Supported);
  auto parsed = PeerRoutingRecordFromObject(v2);
  ASSERT_TRUE(static_cast<bool>(parsed)) << parsed.error().message;
  EXPECT_TRUE(static_cast<bool>(VerifyPeerRoutingRecord(*parsed, keys->public_key)));

  const auto refusal = [](const common::Object& object) {
    auto read = PeerRoutingRecordFromObject(object);
    EXPECT_FALSE(static_cast<bool>(read));
    return read ? PeerRoutingRecordErr::Malformed : read.error().GetCode();
  };

  common::Object v1 = v2; // what v9 wrote: version 1, `signature_alg`, an untyped signature
  v1.set("version", int64_t{1});
  v1.set("signature_alg", "ml-dsa-65");
  EXPECT_EQ(PeerRoutingRecordSupportOf(v1), PeerRoutingRecordSupport::OlderVersion);
  EXPECT_EQ(refusal(v1), PeerRoutingRecordErr::Older);

  common::Object no_version = v2;
  no_version.erase("version");
  EXPECT_EQ(PeerRoutingRecordSupportOf(no_version), PeerRoutingRecordSupport::OlderVersion) << "v1 always wrote 1";
  EXPECT_EQ(refusal(no_version), PeerRoutingRecordErr::Older);

  common::Object newer = v2;
  newer.set("version", int64_t{3});
  EXPECT_EQ(PeerRoutingRecordSupportOf(newer), PeerRoutingRecordSupport::UnsupportedVersion);
  EXPECT_EQ(refusal(newer), PeerRoutingRecordErr::NewerVersion);

  common::Object four = v2;
  four.set("version", int64_t{4});
  EXPECT_EQ(PeerRoutingRecordSupportOf(four), PeerRoutingRecordSupport::UnsupportedVersion);
  EXPECT_EQ(refusal(four), PeerRoutingRecordErr::NewerVersion);

  // 3 is the record with no address (docs/DHT.md § 8.5): read, and its form decides it.
  common::Object relays_only = v2;
  relays_only.set("version", int64_t{3});
  relays_only.set("multiaddrs", common::makeArray({}));
  EXPECT_EQ(PeerRoutingRecordSupportOf(relays_only), PeerRoutingRecordSupport::Supported);
  EXPECT_EQ(refusal(relays_only), PeerRoutingRecordErr::Malformed) << "no address and no relay named";
  common::Object relays_only_absent = relays_only;
  relays_only_absent.erase("multiaddrs");
  EXPECT_EQ(PeerRoutingRecordSupportOf(relays_only_absent), PeerRoutingRecordSupport::Supported);

  common::Object odd = v2;
  odd.set("version", "2.0");
  EXPECT_EQ(PeerRoutingRecordSupportOf(odd), PeerRoutingRecordSupport::UnsupportedVersion);

  common::Object other_alg = v2; // a signature of an algorithm this build does not know (a later ML-DSA, say)
  other_alg.set("signature_b64", WithAlgId(v2.getString("signature_b64").value_or(""), 2));
  EXPECT_EQ(PeerRoutingRecordSupportOf(other_alg), PeerRoutingRecordSupport::Supported) << "the version is fine";
  EXPECT_EQ(refusal(other_alg), PeerRoutingRecordErr::UnknownAlgorithm);
  EXPECT_TRUE(PeerRoutingRecordNeedsUpdate(PeerRoutingRecordErr::UnknownAlgorithm));
  EXPECT_FALSE(PeerRoutingRecordNeedsUpdate(PeerRoutingRecordErr::Older));
  EXPECT_FALSE(PeerRoutingRecordNeedsUpdate(PeerRoutingRecordErr::BadSignature));
}

// ---- the server ----

class DhtVersionCompatTest : public ::testing::Test {
protected:
  void SetUp() override {
    auto created = test::AmpMeshHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
    h_ = std::move(*created);
    ASSERT_TRUE(static_cast<bool>(h_->runtime_a->RegisterEndpoint("seed", h_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(h_->runtime_b->RegisterEndpoint("client", h_->ma_a)));
  }

  AmpDhtProtocolConfig ClientConfig(const bool participate) const {
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = h_->peer_id_a;
    cfg.listen_multiaddrs = {h_->ma_a};
    cfg.device_signing_secret = h_->alice.ml_dsa_secret_key;
    cfg.device_signing_public = h_->alice.ml_dsa_public_key;
    cfg.query_peer_keys = {"seed"};
    cfg.participate = participate;
    return cfg;
  }

  std::string Ask(const std::string& request) {
    const test::RawJsonReplies replies =
        test::RawJsonExchange(*h_->runtime_a, [this] { h_->PumpBoth(); }, "seed", kDhtProtocolId, {request});
    EXPECT_EQ(replies.frames.size(), 1u) << request;
    return replies.frames.empty() ? std::string() : replies.frames.front();
  }

  /** B answers every DHT request with `answer(request)`. */
  void FakeSeed(std::function<std::string(const common::Object&)> answer) {
    h_->runtime_b->SetProtocolHandler(
        kDhtProtocolId, [this, answer = std::move(answer)](pp::amp::LinkHandle, const std::string& remote_peer_id,
                                                           const uint32_t channel_id) {
          auto holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
          *holder = h_->runtime_b->BindChannel(
              remote_peer_id, channel_id, pp::amp::ControlJsonChannelPolicy(),
              [holder, answer](Roe<std::vector<uint8_t>> frame) {
                if (frame && *holder) {
                  const std::string reply = answer(Parse(std::string(frame->begin(), frame->end())));
                  (void)(*holder)->Send(std::vector<uint8_t>(reply.begin(), reply.end()));
                }
                return true;
              });
          fake_sessions_.push_back(*holder);
        });
  }

  AmpDhtProtocol::FindPeerRoe Find(AmpDhtProtocol& client, const std::string& target) {
    SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
    client.FindPeer(target, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
    h_->PumpUntil([&]() { return wait.IsSettled(); }, 3000);
    return wait.Wait(std::chrono::seconds(5), AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::Timeout, "unsettled"));
  }

  /** Find, pumping up to `within_ms` (a walk that waits out a silent peer's ask). */
  AmpDhtProtocol::FindPeerRoe FindWithin(AmpDhtProtocol& client, const std::string& target, const int within_ms) {
    SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
    client.FindPeer(target, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
    h_->PumpUntil([&]() { return wait.IsSettled(); }, within_ms);
    return wait.Wait(std::chrono::seconds(5), AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::Timeout, "unsettled"));
  }

  /** "silent": a query peer at an address where nothing answers. */
  void RegisterSilent() {
    pp::adp::IpEndpoint nowhere = h_->addr_b;
    nowhere.port = static_cast<uint16_t>(nowhere.port + 1000);
    const auto at = pp::amp::FormatAdpMultiaddr(nowhere, "QmSilentQueryPeer");
    ASSERT_TRUE(static_cast<bool>(at));
    ASSERT_TRUE(static_cast<bool>(h_->runtime_a->RegisterEndpoint("silent", *at)));
  }

  std::unique_ptr<test::AmpMeshHarness> h_;
  std::vector<std::shared_ptr<pp::amp::ChannelSession>> fake_sessions_;
};

TEST_F(DhtVersionCompatTest, AV9RequestIsServedAndAMismatchNamesOurVersions) {
  AmpDhtProtocol seed(*h_->runtime_b);
  AmpDhtProtocolConfig seed_cfg;
  seed_cfg.local_peer_id = h_->peer_id_b;
  seed_cfg.participate = true;
  seed.Configure(seed_cfg);
  seed.Start();

  const common::Object pong = Parse(Ask(R"({"op":"ping","req_id":"r1","version":1})"));
  EXPECT_EQ(pong.getString("op").value_or(""), "pong");
  EXPECT_EQ(pong.getString("peer_id").value_or(""), h_->peer_id_b);

  const common::Object newer = Parse(Ask(R"({"op":"ping","req_id":"r2","version":2})"));
  EXPECT_EQ(newer.getString("op").value_or(""), "error");
  EXPECT_EQ(newer.getString("code").value_or(""), "bad_version");
  EXPECT_EQ(newer.getString("req_id").value_or(""), "r2");
  EXPECT_EQ(SupportedVersionsText(newer), "1");

  // As v9.0.0 did: a request without a version is refused too (the check stays strict, and first).
  const common::Object none = Parse(Ask(R"({"op":"find_peer","req_id":"r3","peer_id":"x"})"));
  EXPECT_EQ(none.getString("code").value_or(""), "bad_version");
  seed.Stop();
}

TEST_F(DhtVersionCompatTest, AStoreOfARecordWeCannotReadIsATypedBadVersion) {
  AmpDhtProtocol seed(*h_->runtime_b);
  AmpDhtProtocolConfig seed_cfg;
  seed_cfg.local_peer_id = h_->peer_id_b;
  seed_cfg.participate = true;
  seed.Configure(seed_cfg);
  seed.Start();

  const PeerRoutingRecord record = SignedRecord(h_->peer_id_a, h_->ma_a, h_->alice);
  const auto store = [](const common::Object& record_obj) {
    common::Object request;
    request.set("op", "store");
    request.set("req_id", "s");
    request.set("version", int64_t{1});
    request.set("record", record_obj);
    return common::DumpJson(request);
  };

  const auto refused_code = [&](const common::Object& record_obj) {
    const common::Object refused = Parse(Ask(store(record_obj)));
    return refused.getString("code").value_or("");
  };
  common::Object newer = PeerRoutingRecordToObject(record);
  newer.set("version", int64_t{3});
  const common::Object refused = Parse(Ask(store(newer)));
  EXPECT_EQ(refused.getString("code").value_or(""), "bad_version") << common::DumpJson(refused);
  EXPECT_EQ(SupportedVersionsText(refused, "record_versions"), "2, 3");
  ASSERT_NE(refused.getArray("signature_algs"), nullptr);

  common::Object v1 = PeerRoutingRecordToObject(record); // a v9 node's STORE: below the floor
  v1.set("version", int64_t{1});
  v1.set("signature_alg", "ml-dsa-65");
  EXPECT_EQ(refused_code(v1), "bad_version") << "older: the same typed code, never bad_signature";

  common::Object other_alg = PeerRoutingRecordToObject(record);
  other_alg.set("signature_b64", WithAlgId(other_alg.getString("signature_b64").value_or(""), 2));
  EXPECT_EQ(refused_code(other_alg), "bad_version") << "not bad_signature";

  const PeerRoutingRecord critical = SignedRecord(h_->peer_id_a, h_->ma_a, h_->alice, CriticalArea());
  EXPECT_EQ(refused_code(PeerRoutingRecordToObject(critical)), "bad_version") << "verifies, then update needed";

  common::Object forged = PeerRoutingRecordToObject(record);
  forged.set("seq", int64_t{99});
  EXPECT_EQ(refused_code(forged), "bad_signature");
  EXPECT_FALSE(seed.LocalRecord(h_->peer_id_a).has_value());

  // The record as this build publishes it: stored, with the sender's typed key.
  const common::Object stored = Parse(Ask(store(PeerRoutingRecordToObject(record))));
  EXPECT_EQ(stored.getString("op").value_or(""), "store_result") << common::DumpJson(stored);
  EXPECT_TRUE(stored.getIf<bool>("ok").value_or(false));
  ASSERT_TRUE(seed.LocalRecord(h_->peer_id_a).has_value());
  EXPECT_EQ(seed.LocalRecord(h_->peer_id_a)->public_key_b64, record.public_key_b64);
  seed.Stop();
}

/** `record`, signed again by `identity` with `issued_at` (seconds) and `seq` as given. */
PeerRoutingRecord Resigned(PeerRoutingRecord record, const pp::amp::MshIdentity& identity, const int64_t issued_at,
                           const int64_t seq) {
  record.issued_at = issued_at;
  record.seq = seq;
  record.signature_b64.clear();
  const std::string key = record.public_key_b64;
  auto signed_record = SignPeerRoutingRecord(record, identity.ml_dsa_secret_key);
  EXPECT_TRUE(static_cast<bool>(signed_record));
  signed_record->public_key_b64 = key;
  return *signed_record;
}

/** A STORE request carrying `record`. */
std::string StoreRequest(const PeerRoutingRecord& record) {
  common::Object request;
  request.set("op", "store");
  request.set("req_id", "s");
  request.set("version", int64_t{1});
  request.set("record", PeerRoutingRecordToObject(record));
  return common::DumpJson(request);
}

// A store takes no record whose issued_at or seq (ms) is more than five minutes ahead of its own clock: a writer's
// time is bounded by the reader's clock plus the skew. Within five minutes, taken.
TEST_F(DhtVersionCompatTest, AStoreOfARecordMoreThanFiveMinutesAheadIsRefused) {
  AmpDhtProtocol seed(*h_->runtime_b);
  AmpDhtProtocolConfig seed_cfg;
  seed_cfg.local_peer_id = h_->peer_id_b;
  seed_cfg.participate = true;
  seed.Configure(seed_cfg);
  seed.Start();
  const PeerRoutingRecord base = SignedRecord(h_->peer_id_a, h_->ma_a, h_->alice);
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  const auto code_of = [&](const PeerRoutingRecord& record) {
    const common::Object answer = Parse(Ask(StoreRequest(record)));
    return answer.getString("code").value_or(answer.getString("op").value_or(""));
  };
  EXPECT_EQ(code_of(Resigned(base, h_->alice, now + 310, 1)), "ahead") << "issued ahead";
  EXPECT_EQ(code_of(Resigned(base, h_->alice, now, (now + 310) * 1000)), "ahead") << "numbered ahead";
  EXPECT_FALSE(seed.LocalRecord(h_->peer_id_a).has_value());
  EXPECT_EQ(code_of(Resigned(base, h_->alice, now + 290, (now + 290) * 1000)), "store_result") << "within the skew";
  ASSERT_TRUE(seed.LocalRecord(h_->peer_id_a).has_value());
  seed.Stop();
}

// docs/DHT.md § 4.3, § 4.5b: a STORE whose `issued_at` or `seq` is at 0 or at the type's most.
TEST_F(DhtVersionCompatTest, AStoreAtZeroOrAtTheTypesMostIsAnsweredByItsRule) {
  AmpDhtProtocol seed(*h_->runtime_b);
  AmpDhtProtocolConfig seed_cfg;
  seed_cfg.local_peer_id = h_->peer_id_b;
  seed_cfg.participate = true;
  seed.Configure(seed_cfg);
  seed.Start();
  const PeerRoutingRecord base = SignedRecord(h_->peer_id_a, h_->ma_a, h_->alice);
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  constexpr int64_t kMost = std::numeric_limits<int64_t>::max();
  const auto code_of = [&](const PeerRoutingRecord& record) {
    const common::Object answer = Parse(Ask(StoreRequest(record)));
    return answer.getString("code").value_or(answer.getString("op").value_or(""));
  };
  EXPECT_EQ(code_of(Resigned(base, h_->alice, 0, now * 1000)), "expired") << "issued at 0";
  EXPECT_EQ(code_of(Resigned(base, h_->alice, kMost, now * 1000)), "expired")
      << "issued at the most: its end overflows";
  EXPECT_EQ(code_of(Resigned(base, h_->alice, now, kMost)), "ahead") << "numbered at the most";
  EXPECT_FALSE(seed.LocalRecord(h_->peer_id_a).has_value());
  EXPECT_EQ(code_of(Resigned(base, h_->alice, now, 0)), "store_result") << "numbered at 0";
  ASSERT_TRUE(seed.LocalRecord(h_->peer_id_a).has_value());
  EXPECT_EQ(code_of(Resigned(base, h_->alice, now, kMost)), "ahead")
      << "at the most, over one held: ahead, not a regression";
  EXPECT_EQ(seed.LocalRecord(h_->peer_id_a)->seq, 0);
  seed.Stop();
}

// A store whose clock stepped back holds a record now far ahead of it: the subject's next record takes its place, where
// a seq below a held one is otherwise refused.
TEST_F(DhtVersionCompatTest, AHeldRecordFarAheadOfTheStoresClockGivesWayToTheNext) {
  int64_t wall_ms = static_cast<int64_t>(std::time(nullptr)) * 1000;
  AmpDhtProtocol seed(*h_->runtime_b, AmpDhtProtocol::WorkerPost{},
                      DhtClocks{.wall_ms = [&wall_ms] { return wall_ms; }});
  AmpDhtProtocolConfig seed_cfg;
  seed_cfg.local_peer_id = h_->peer_id_b;
  seed_cfg.participate = true;
  seed.Configure(seed_cfg);
  seed.Start();
  const PeerRoutingRecord base = SignedRecord(h_->peer_id_a, h_->ma_a, h_->alice);
  const int64_t then = wall_ms / 1000;
  const common::Object taken = Parse(Ask(StoreRequest(Resigned(base, h_->alice, then, wall_ms))));
  ASSERT_EQ(taken.getString("op").value_or(""), "store_result") << common::DumpJson(taken);
  wall_ms -= 10 * 60 * 1000; // the store's clock steps back ten minutes
  const int64_t now = wall_ms / 1000;
  const common::Object next = Parse(Ask(StoreRequest(Resigned(base, h_->alice, now, wall_ms))));
  EXPECT_EQ(next.getString("op").value_or(""), "store_result") << common::DumpJson(next);
  ASSERT_TRUE(seed.LocalRecord(h_->peer_id_a).has_value());
  EXPECT_EQ(seed.LocalRecord(h_->peer_id_a)->seq, wall_ms);
  seed.Stop();
}

// A record in an answer more than five minutes ahead of this host's clock is not taken, and not held against the
// peer that served it (its clock may differ from ours); one within five minutes is.
TEST_F(DhtVersionCompatTest, ARecordFarAheadInAnAnswerIsSkippedAndNotCountedAgainstThePeer) {
  std::map<std::string, common::Object> records; // by PeerId
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  const auto add = [&](const int64_t issued_at, const int64_t seq) {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    EXPECT_TRUE(static_cast<bool>(keys));
    PeerRoutingRecord record;
    record.peer_id = pp::amp::PeerIdFromIdentityKey(keys->public_key);
    record.seq = seq;
    record.ttl_seconds = 3600;
    record.issued_at = issued_at;
    record.multiaddrs = {"/ip4/203.0.113.9/udp/443/adp/2/p2p/" + record.peer_id};
    auto signed_record = SignPeerRoutingRecord(record, keys->secret_key);
    EXPECT_TRUE(static_cast<bool>(signed_record));
    signed_record->public_key_b64 = PeerRoutingPublicKeyB64(keys->public_key).valueOr("");
    records[record.peer_id] = PeerRoutingRecordToObject(*signed_record);
    return record.peer_id;
  };
  std::vector<std::string> ahead;
  for (int i = 0; i < 2; ++i) {
    ahead.push_back(add(now + 600, 1));            // issued ahead
    ahead.push_back(add(now, (now + 600) * 1000)); // numbered ahead
  }
  const std::string within = add(now + 240, (now + 240) * 1000);
  FakeSeed([&records](const common::Object& request) {
    const std::string target = request.getString("peer_id").value_or("");
    common::Object reply;
    reply.set("op", "find_peer_result");
    reply.set("req_id", request.getString("req_id").value_or(""));
    reply.set("version", int64_t{1});
    reply.set("peer_id", target);
    std::vector<common::Value> list;
    if (const auto it = records.find(target); it != records.end()) {
      list.push_back(common::Value(std::make_shared<common::Object>(it->second)));
    }
    reply.set("records", common::makeArray(std::move(list)));
    reply.set("closer_peers", common::makeArray({}));
    return common::DumpJson(reply);
  });
  AmpDhtProtocol client(*h_->runtime_a);
  client.Configure(ClientConfig(false));
  client.Start();
  for (const std::string& target : ahead) { // past the default penalty threshold (3)
    auto found = Find(client, target);
    ASSERT_FALSE(static_cast<bool>(found)) << target;
    EXPECT_EQ(found.error().GetCode(), DhtClient::Err::NotFound) << found.error().message;
  }
  EXPECT_EQ(client.Stats().soft_reputation_penalized_peers, 0u) << "a clock ahead is not misbehaviour";
  auto found = Find(client, within);
  ASSERT_TRUE(static_cast<bool>(found)) << found.error().message;
  client.Stop();
}

// Version 3 (docs/DHT.md § 8.5): a record with relays and no address is read, stored and served; one labelled 3 that
// carries addresses is a form this build does not read, refused `bad_version` as any newer record is.
TEST_F(DhtVersionCompatTest, AStoreOfARecordWithRelaysAndNoAddressIsKept) {
  AmpDhtProtocol seed(*h_->runtime_b);
  AmpDhtProtocolConfig seed_cfg;
  seed_cfg.local_peer_id = h_->peer_id_b;
  seed_cfg.participate = true;
  seed.Configure(seed_cfg);
  seed.Start();
  const auto store = [](const common::Object& record_obj) {
    common::Object request;
    request.set("op", "store");
    request.set("req_id", "s");
    request.set("version", int64_t{1});
    request.set("record", record_obj);
    return common::DumpJson(request);
  };

  PeerRoutingRecord relays_only;
  relays_only.peer_id = h_->peer_id_a;
  relays_only.seq = 2;
  relays_only.ttl_seconds = 3600;
  relays_only.issued_at = static_cast<int64_t>(std::time(nullptr));
  SetPeerRoutingRecordRelays(relays_only, {h_->peer_id_b});
  auto signed_record = SignPeerRoutingRecord(relays_only, h_->alice.ml_dsa_secret_key);
  ASSERT_TRUE(static_cast<bool>(signed_record)) << signed_record.error().message;
  const common::Object v3 = PeerRoutingRecordToObject(*signed_record);
  EXPECT_EQ(v3.getIf<int64_t>("version").value_or(0), kPeerRoutingRecordRelaysOnlyVersion);

  common::Object with_addresses = PeerRoutingRecordToObject(SignedRecord(h_->peer_id_a, h_->ma_a, h_->alice));
  with_addresses.set("version", int64_t{kPeerRoutingRecordRelaysOnlyVersion});
  EXPECT_EQ(Parse(Ask(store(with_addresses))).getString("code").value_or(""), "bad_version");

  const common::Object stored = Parse(Ask(store(v3)));
  EXPECT_TRUE(stored.getIf<bool>("ok").value_or(false)) << common::DumpJson(stored);
  const auto held = seed.LocalRecord(h_->peer_id_a);
  ASSERT_TRUE(held.has_value());
  EXPECT_TRUE(held->multiaddrs.empty());
  EXPECT_EQ(PeerRoutingRecordRelays(*held), std::vector<std::string>{h_->peer_id_b});
  EXPECT_FALSE(seed.RoutingTable().Contains(h_->peer_id_a)) << "no table entry: there is no address to dial";

  const common::Object found =
      Parse(Ask(R"({"op":"find_peer","req_id":"f","version":1,"peer_id":")" + h_->peer_id_a + R"("})"));
  const common::Array* records = found.getArray("records");
  ASSERT_NE(records, nullptr) << common::DumpJson(found);
  ASSERT_EQ(records->elements.size(), 1u);
  const common::Object* served = common::asObject(records->elements[0]);
  ASSERT_NE(served, nullptr);
  auto read = ReadPeerRoutingRecord(*served);
  ASSERT_TRUE(static_cast<bool>(read)) << read.error().message;
  EXPECT_TRUE(read->multiaddrs.empty());
  seed.Stop();
}

// ---- the client ----

TEST_F(DhtVersionCompatTest, ASeedsBadVersionIsAVersionMismatchNotAProtocolError) {
  FakeSeed([](const common::Object& request) {
    return R"({"op":"error","req_id":")" + request.getString("req_id").value_or("") +
           R"(","version":1,"code":"bad_version","message":"unsupported dht version 1","supported_versions":[2]})";
  });
  AmpDhtProtocol client(*h_->runtime_a);
  client.Configure(ClientConfig(false));
  client.Start();
  auto found = Find(client, "QmSomeone");
  ASSERT_FALSE(static_cast<bool>(found));
  EXPECT_EQ(found.error().GetCode(), DhtClient::Err::VersionMismatch) << found.error().message;
  EXPECT_NE(found.error().message.find("it reads 2"), std::string::npos) << found.error().message;

  // Any other error code stays what it was.
  EXPECT_EQ(DhtClient::FailureFromErrorReply(Parse(R"({"op":"error","code":"rate_limited"})"), "find_peer").GetCode(),
            DhtClient::Err::ProtocolError);
  // Its code is the peer's words in the failure's text: one safe line.
  EXPECT_EQ(
      DhtClient::FailureFromErrorReply(Parse(R"({"op":"error","code":"busy\nWARN forged"})"), "find_peer").message,
      "find_peer: busy WARN forged");
  client.Stop();
  h_->runtime_b->RemoveProtocolHandler(kDhtProtocolId);
}

// A query peer's error reply is its answer: the walk fails as it said, never NobodyAnswered (docs/DHT.md § 8.4).
TEST_F(DhtVersionCompatTest, AWalkWhoseOnlyPeerRepliedWithAnErrorFailsAsItSaid) {
  FakeSeed([](const common::Object& request) {
    return R"({"op":"error","req_id":")" + request.getString("req_id").value_or("") +
           R"(","version":1,"code":"busy","message":"busy"})";
  });
  AmpDhtProtocol client(*h_->runtime_a);
  client.Configure(ClientConfig(false));
  client.Start();
  auto found = Find(client, "QmSomeone");
  ASSERT_FALSE(static_cast<bool>(found));
  EXPECT_EQ(found.error().GetCode(), DhtClient::Err::ProtocolError) << found.error().message;
  client.Stop();
  h_->runtime_b->RemoveProtocolHandler(kDhtProtocolId);
}

TEST_F(DhtVersionCompatTest, APeerThatServesNoDhtIsNotServed) {
  h_->runtime_b->SetRefuseUnhandledOpens(true); // as a product host does: no handler, OpenAck "no handler"
  AmpDhtProtocol client(*h_->runtime_a);
  client.Configure(ClientConfig(false));
  client.Start();
  auto found = Find(client, "QmSomeone");
  ASSERT_FALSE(static_cast<bool>(found));
  EXPECT_EQ(found.error().GetCode(), DhtClient::Err::NotServed) << found.error().message;
  client.Stop();
}

// A peer that said it serves no DHT is not dialed again while held (from 1 min, doubling to 30 min): a host's every
// walk no longer asks it. Its row changing what it offers (ForgetNotServed) ends the hold at once.
TEST_F(DhtVersionCompatTest, APeerThatServesNoDhtIsHeldUntilItsOffersChange) {
  EXPECT_EQ(DhtClient::NextNotServedHoldMs(0), 60'000);
  EXPECT_EQ(DhtClient::NextNotServedHoldMs(60'000), 120'000);
  EXPECT_EQ(DhtClient::NextNotServedHoldMs(16 * 60'000), 30 * 60'000);
  EXPECT_EQ(DhtClient::NextNotServedHoldMs(30 * 60'000), 30 * 60'000);

  h_->runtime_b->SetRefuseUnhandledOpens(true);
  AmpDhtProtocol client(*h_->runtime_a);
  client.Configure(ClientConfig(false));
  client.Start();
  auto first = Find(client, "QmSomeone");
  ASSERT_FALSE(static_cast<bool>(first));
  EXPECT_EQ(first.error().GetCode(), DhtClient::Err::NotServed) << first.error().message;

  // It starts serving; held, it is not asked.
  FakeSeed([](const common::Object& request) {
    return R"({"op":"error","req_id":")" + request.getString("req_id").value_or("") +
           R"(","version":1,"code":"bad_version","message":"unsupported dht version 1","supported_versions":[2]})";
  });
  auto held = Find(client, "QmSomeone");
  ASSERT_FALSE(static_cast<bool>(held));
  EXPECT_EQ(held.error().GetCode(), DhtClient::Err::NotServed) << held.error().message;
  EXPECT_TRUE(fake_sessions_.empty()) << "not dialed while held";

  client.ForgetNotServed("seed"); // its row now offers dht
  auto asked = Find(client, "QmSomeone");
  ASSERT_FALSE(static_cast<bool>(asked));
  EXPECT_EQ(asked.error().GetCode(), DhtClient::Err::VersionMismatch) << asked.error().message;
  EXPECT_FALSE(fake_sessions_.empty());
  client.Stop();
}

// A peer under its not-served hold gave no word in this walk (the hold answered for it, nothing was sent): with the
// other query peer silent, nobody answered (docs/DHT.md § 8.4).
TEST_F(DhtVersionCompatTest, AWalkWhosePeerIsHeldAsServingNoDhtAndTheRestSilentIsNobodyAnswered) {
  h_->runtime_b->SetRefuseUnhandledOpens(true); // B serves no DHT
  RegisterSilent();
  AmpDhtProtocolConfig cfg = ClientConfig(false);
  cfg.query_peer_keys = {"seed", "silent"};
  AmpDhtProtocol client(*h_->runtime_a);
  client.Configure(cfg);
  client.Start();
  auto first = FindWithin(client, "QmSomeone", 40'000);
  ASSERT_FALSE(static_cast<bool>(first));
  EXPECT_NE(first.error().GetCode(), DhtClient::Err::NobodyAnswered) << "B said it serves no DHT, in this walk";

  auto held = FindWithin(client, "QmSomeone", 40'000);
  ASSERT_FALSE(static_cast<bool>(held));
  EXPECT_EQ(held.error().GetCode(), DhtClient::Err::NobodyAnswered) << held.error().message;
  client.Stop();
}

// A walk whose every ask ended before anything left this host (no address known for its one query peer) sent nothing:
// no NobodyAnswered, which counts only asks that left (docs/DHT.md § 8.4).
TEST_F(DhtVersionCompatTest, AWalkWhoseAsksAllEndedHereIsNoNobodyAnswered) {
  AmpDhtProtocolConfig cfg = ClientConfig(false);
  cfg.query_peer_keys = {"unlisted"}; // no endpoint registered for it
  AmpDhtProtocol client(*h_->runtime_a);
  client.Configure(cfg);
  client.Start();
  auto found = FindWithin(client, "QmSomeone", 40'000);
  ASSERT_FALSE(static_cast<bool>(found));
  EXPECT_NE(found.error().GetCode(), DhtClient::Err::NobodyAnswered) << found.error().message;
  client.Stop();
}

// A record the client cannot read is "update needed": skipped, and the peer that served it is not penalized — unlike
// a malformed one, whose third strike puts the peer in its cooldown.
TEST_F(DhtVersionCompatTest, ARecordWeCannotReadIsSkippedAndNotCountedAgainstThePeer) {
  const auto answer_with = [this](const std::function<void(common::Object&)>& edit) {
    FakeSeed([this, edit](const common::Object& request) {
      const std::string target = request.getString("peer_id").value_or("");
      common::Object record = PeerRoutingRecordToObject(SignedRecord(h_->peer_id_a, h_->ma_a, h_->alice));
      record.set("peer_id", target); // the signature no longer holds; every case here is refused before it
      record.set("multiaddrs", common::makeArray({common::Value("/ip4/203.0.113.1/udp/443/adp/2/p2p/" + target)}));
      edit(record);
      common::Object reply;
      reply.set("op", "find_peer_result");
      reply.set("req_id", request.getString("req_id").value_or(""));
      reply.set("version", int64_t{1});
      reply.set("peer_id", target);
      reply.set("records", common::makeArray({common::Value(std::make_shared<common::Object>(record))}));
      reply.set("closer_peers", common::makeArray({}));
      return common::DumpJson(reply);
    });
  };

  answer_with([](common::Object& record) { record.set("version", int64_t{3}); });
  AmpDhtProtocol client(*h_->runtime_a);
  client.Configure(ClientConfig(false));
  client.Start();
  for (int i = 0; i < 4; ++i) { // past the default penalty threshold (3)
    auto found = Find(client, "QmNewer" + std::to_string(i));
    ASSERT_FALSE(static_cast<bool>(found));
    EXPECT_EQ(found.error().GetCode(), DhtClient::Err::NotFound) << found.error().message;
  }
  EXPECT_EQ(client.Stats().records_update_needed, 4u);
  EXPECT_EQ(client.Stats().soft_reputation_penalized_peers, 0u) << "update needed is not misbehaviour";

  answer_with([](common::Object& record) {
    record.set("signature_b64", WithAlgId(record.getString("signature_b64").value_or(""), 2));
  });
  auto found = Find(client, "QmOtherAlg");
  ASSERT_FALSE(static_cast<bool>(found));
  EXPECT_EQ(client.Stats().records_update_needed, 5u);
  EXPECT_EQ(client.Stats().soft_reputation_penalized_peers, 0u);

  // A v1 record (a v9 node's): older, skipped, not misbehaviour either.
  answer_with([](common::Object& record) { record.set("version", int64_t{1}); });
  for (int i = 0; i < 4; ++i) {
    (void)Find(client, "QmOlder" + std::to_string(i));
  }
  EXPECT_EQ(client.Stats().records_older, 4u);
  EXPECT_EQ(client.Stats().soft_reputation_penalized_peers, 0u);

  // One that verifies and carries an unknown critical entry: update needed, after the signature.
  std::map<std::string, common::Object> critical_records; // by PeerId: each verifies on its own
  for (int i = 0; i < 4; ++i) {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    ASSERT_TRUE(static_cast<bool>(keys));
    PeerRoutingRecord record;
    record.peer_id = pp::amp::PeerIdFromIdentityKey(keys->public_key);
    record.seq = 1;
    record.ttl_seconds = 3600;
    record.issued_at = static_cast<int64_t>(std::time(nullptr));
    record.multiaddrs = {"/ip4/203.0.113.9/udp/443/adp/2/p2p/" + record.peer_id};
    record.ext = CriticalArea();
    auto signed_record = SignPeerRoutingRecord(record, keys->secret_key);
    ASSERT_TRUE(static_cast<bool>(signed_record));
    signed_record->public_key_b64 = PeerRoutingPublicKeyB64(keys->public_key).valueOr("");
    critical_records[record.peer_id] = PeerRoutingRecordToObject(*signed_record);
  }
  FakeSeed([&critical_records](const common::Object& request) {
    const std::string target = request.getString("peer_id").value_or("");
    common::Object reply;
    reply.set("op", "find_peer_result");
    reply.set("req_id", request.getString("req_id").value_or(""));
    reply.set("version", int64_t{1});
    reply.set("peer_id", target);
    std::vector<common::Value> records;
    if (auto it = critical_records.find(target); it != critical_records.end()) {
      records.emplace_back(std::make_shared<common::Object>(it->second));
    }
    reply.set("records", common::makeArray(std::move(records)));
    reply.set("closer_peers", common::makeArray({}));
    return common::DumpJson(reply);
  });
  const uint64_t update_needed_before = client.Stats().records_update_needed;
  for (const auto& [peer_id, record] : critical_records) {
    auto critical = Find(client, peer_id);
    EXPECT_FALSE(static_cast<bool>(critical)) << "not used";
  }
  EXPECT_EQ(client.Stats().records_update_needed, update_needed_before + 4);
  EXPECT_EQ(client.Stats().soft_reputation_penalized_peers, 0u);

  // Control: a malformed record (its multiaddr names another peer) is misbehaviour, as before.
  answer_with([](common::Object& record) { record.erase("public_key_b64"); });
  for (int i = 0; i < 3; ++i) {
    (void)Find(client, "QmMalformed" + std::to_string(i));
  }
  EXPECT_EQ(client.Stats().soft_reputation_penalized_peers, 1u);
  client.Stop();
  h_->runtime_b->RemoveProtocolHandler(kDhtProtocolId);
}

TEST(DhtPublishBackoffTest, APublishWhoseClosestMovedGoesAgainLaterEachTimeUpToTheRepublish) {
  EXPECT_EQ(DhtClient::NextPublishSettleSeconds(0, 3600), DhtClient::kPublishSettleFirstSeconds);
  EXPECT_EQ(DhtClient::NextPublishSettleSeconds(60, 3600), 120);
  EXPECT_EQ(DhtClient::NextPublishSettleSeconds(960, 3600), 1800) << "at most ttl / 2";
  EXPECT_EQ(DhtClient::NextPublishSettleSeconds(1800, 3600), 1800);
  EXPECT_EQ(DhtClient::NextPublishSettleSeconds(0, 60), 30) << "a short ttl: its republish floor (30 s)";
}

// docs/DHT.md § 4.5: the host's own record's seq is the wall time in ms, or one above the last if that is not above it.
TEST(DhtSelfSeqTest, TheSeqIsTheWallTimeOrOneAboveTheLast) {
  constexpr int64_t kWall = int64_t{1'800'000'000} * 1000;
  EXPECT_EQ(DhtClient::NextSelfSeq(0, kWall), kWall) << "the first: the wall time";
  EXPECT_EQ(DhtClient::NextSelfSeq(kWall, kWall + 1000), kWall + 1000);
  EXPECT_EQ(DhtClient::NextSelfSeq(kWall, kWall), kWall + 1) << "the wall did not move";
  EXPECT_EQ(DhtClient::NextSelfSeq(kWall + 5000, kWall), kWall + 5001) << "the last above the clock (it was ahead)";
  EXPECT_EQ(DhtClient::NextSelfSeq(0, 0), 1) << "a clock at 0 (unset)";
  EXPECT_EQ(DhtClient::NextSelfSeq(1, 0), 2);
  EXPECT_EQ(DhtClient::NextSelfSeq(7, -1), 8) << "a clock below 0";
  EXPECT_EQ(DhtClient::NextSelfSeq(kWall, -kWall), -kWall) << "far below the last: the wall time (see below)";
}

// docs/DHT.md § 4.5: the seq is never more than five minutes ahead of the host's own clock, which a store would refuse.
TEST(DhtSelfSeqTest, AfterTheClockSteppedBackMoreThanFiveMinutesTheSeqIsTheWallTime) {
  constexpr int64_t kWall = int64_t{1'800'000'000} * 1000;
  constexpr int64_t kAheadMs = kDhtRecordAheadSeconds * 1000;
  EXPECT_EQ(DhtClient::NextSelfSeq(kWall + kAheadMs - 1, kWall), kWall + kAheadMs)
      << "at the bound: one above the last";
  EXPECT_EQ(DhtClient::NextSelfSeq(kWall + kAheadMs, kWall), kWall) << "past the bound: the wall time";
  EXPECT_EQ(DhtClient::NextSelfSeq(kWall + 10 * 60 * 1000, kWall), kWall) << "stepped back ten minutes";
  EXPECT_EQ(DhtClient::NextSelfSeq(std::numeric_limits<int64_t>::max() - 1, kWall), kWall);
  EXPECT_EQ(DhtClient::NextSelfSeq(std::numeric_limits<int64_t>::max(), kWall), kWall) << "no overflow";
  // At or below 0 only on a clock at or below 0: the record signed then says an issued_at not positive (expired).
  EXPECT_EQ(DhtClient::NextSelfSeq(kWall, 0), 0) << "a clock at 0, the last far above";
  EXPECT_EQ(DhtClient::NextSelfSeq(kWall, -1), -1) << "a clock below 0";
  EXPECT_EQ(DhtClient::NextSelfSeq(std::numeric_limits<int64_t>::max(), std::numeric_limits<int64_t>::min()),
            std::numeric_limits<int64_t>::min())
      << "at the type's ends";
  EXPECT_EQ(DhtClient::NextSelfSeq(-1, kWall), kWall) << "the clock back: the wall time again";
}

TEST(DhtPublishBackoffTest, ARefusedPublishWaitsLongerEachTimeUpToTheRepublish) {
  EXPECT_EQ(DhtClient::NextPublishBackoffSeconds(0, 3600), DhtClient::kPublishRetrySeconds);
  EXPECT_EQ(DhtClient::NextPublishBackoffSeconds(10, 3600), 20);
  EXPECT_EQ(DhtClient::NextPublishBackoffSeconds(20, 3600), 40);
  EXPECT_EQ(DhtClient::NextPublishBackoffSeconds(1280, 3600), 1800) << "at most ttl / 2";
  EXPECT_EQ(DhtClient::NextPublishBackoffSeconds(1800, 3600), 1800);
  EXPECT_EQ(DhtClient::NextPublishBackoffSeconds(20, 60), 30) << "a short ttl: its republish floor (30 s)";
  EXPECT_TRUE(DhtClient::IsRefusal(DhtClient::Err::VersionMismatch));
  EXPECT_TRUE(DhtClient::IsRefusal(DhtClient::Err::NotServed));
  EXPECT_FALSE(DhtClient::IsRefusal(DhtClient::Err::Timeout)) << "silence is retried soon, as before";
  EXPECT_FALSE(DhtClient::IsRefusal(DhtClient::Err::ChannelFailed));
}

// A publish every peer refused (a version it does not read, or no DHT) backs off; one that is heard does not.
TEST_F(DhtVersionCompatTest, APublishEveryPeerRefusedBacksOff) {
  const auto publish_once = [this](AmpDhtProtocol& client) {
    client.Configure(ClientConfig(true));
    client.Start();
    client.Tick();
    h_->PumpUntil([&]() { return client.Stats().self_publishes >= 1; }, 3000);
    EXPECT_GE(client.Stats().self_publishes, 1u);
    h_->PumpUntil([]() { return false; }, 50); // the stores settle
    const int64_t backoff = client.Stats().publish_backoff_seconds;
    client.Stop();
    return backoff;
  };

  FakeSeed([](const common::Object& request) {
    return R"({"op":"error","req_id":")" + request.getString("req_id").value_or("") +
           R"(","version":1,"code":"bad_version","message":"x","supported_versions":[2]})";
  });
  {
    AmpDhtProtocol client(*h_->runtime_a);
    EXPECT_EQ(publish_once(client), DhtClient::kPublishRetrySeconds) << "refused: the backoff starts";
  }
  h_->runtime_b->RemoveProtocolHandler(kDhtProtocolId);

  h_->runtime_b->SetRefuseUnhandledOpens(true);
  {
    AmpDhtProtocol client(*h_->runtime_a);
    EXPECT_EQ(publish_once(client), DhtClient::kPublishRetrySeconds) << "not served: the same";
  }

  // A v9-style seed that answers: no backoff.
  AmpDhtProtocol seed(*h_->runtime_b);
  AmpDhtProtocolConfig seed_cfg;
  seed_cfg.local_peer_id = h_->peer_id_b;
  seed_cfg.participate = true;
  seed.Configure(seed_cfg);
  seed.Start();
  {
    AmpDhtProtocol client(*h_->runtime_a);
    EXPECT_EQ(publish_once(client), 0) << "heard";
  }
  seed.Stop();
}

} // namespace
} // namespace pp::mesh
