// Writes the fuzz targets' seeds (README.md): `pp_mesh_fuzz_seeds <tests/fuzz>`. A served protocol's seed is what a
// client says, and where a request needs what the server answered (a quote's id, a session's token), the seed grows by
// replay: the target's own run (support/served.h) of the seed so far gives the answer the next request names. The same
// bytes come out every run, but a DHT record's age is read from the wall clock (README.md).

#include "support/fuzz_records.h"
#include "support/mesh_fuzz_host.h"
#include "support/answered.h"
#include "support/served.h"

#include "amp/link/Types.h"
#include "common/ValueJson.h"
#include "mesh/dht/DhtRecordCodec.h"
#include "mesh/l4/shared/MediaFrame.h"
#include "mesh/reachability/punch/PunchLogic.h"

#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace pp::mesh;
using Records = std::vector<std::pair<uint8_t, std::vector<uint8_t>>>;

std::filesystem::path g_root;
int g_written = 0;

std::vector<uint8_t> Bytes(const std::string& text) {
  return {text.begin(), text.end()};
}

std::vector<uint8_t> Json(const pp::common::Object& object) {
  return Bytes(pp::common::DumpJson(object));
}

void Write(const std::string& dir, const std::string& name, const std::vector<uint8_t>& bytes) {
  std::filesystem::create_directories(g_root / dir);
  std::ofstream out(g_root / dir / name, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  ++g_written;
}

void WriteRecords(const std::string& dir, const std::string& name, const Records& records) {
  Write(dir, name, fuzz::JoinRecords(records));
}

/** What the server answered `records`, run as the target runs them. */
fuzz::Heard Replay(size_t (*serve)(std::span<const uint8_t>, fuzz::Heard*), const Records& records) {
  const std::vector<uint8_t> input = fuzz::JoinRecords(records);
  fuzz::Heard heard;
  (void)serve(input, &heard);
  return heard;
}

/** The first answer that has `field`, as text ("" when none). */
std::string Field(const fuzz::Heard& heard, const char* field) {
  for (const std::string& frame : heard) {
    if (auto root = pp::common::TryParseObject(frame)) {
      if (auto value = root->getString(field)) {
        return *value;
      }
    }
  }
  return {};
}

/** A's and B's ids and addresses, as every target's pair has them (the stream starts again for each pair). */
struct PairNames {
  std::string peer_a, peer_b, ma_a, ma_b;
  pp::amp::MshIdentity alice, bob;
};

PairNames Names() {
  auto pair = fuzz::MakeFuzzPair();
  return {pair->peer_id_a, pair->peer_id_b, pair->ma_a, pair->ma_b, pair->alice, pair->bob};
}

/** `peer`'s routing record at `ma`, signed now by `identity` (a record's age is the wall clock's: README.md). */
PeerRoutingRecord SignedRecord(const std::string& peer, const std::string& ma, const pp::amp::MshIdentity& identity) {
  PeerRoutingRecord record;
  record.peer_id = peer;
  record.seq = 1;
  record.ttl_seconds = 3600;
  record.issued_at = static_cast<int64_t>(std::time(nullptr));
  record.multiaddrs = {ma};
  auto signed_record = SignPeerRoutingRecord(record, identity.ml_dsa_secret_key);
  if (!signed_record) {
    std::fprintf(stderr, "cannot sign the record\n");
    std::exit(1);
  }
  signed_record->public_key_b64 = PeerRoutingPublicKeyB64(identity.ml_dsa_public_key).valueOr("");
  return *signed_record;
}

/** A pp-specs vector file, parsed. */
pp::common::Object Vectors(const char* file) {
  std::ifstream in(std::filesystem::path(PP_SPECS_VECTORS_DIR) / file, std::ios::binary);
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  auto root = pp::common::TryParseObject(text);
  if (!root) {
    std::fprintf(stderr, "cannot read %s\n", file);
    std::exit(1);
  }
  return *root;
}

// ---- group A: what a node serves ----

void DhtServer(const PairNames& names) {
  const std::string dir = "dht_server";
  WriteRecords(dir, "ping_find",
               {{0, Bytes(R"({"op":"ping","req_id":"r1","version":1})")},
                {0, Bytes(R"({"op":"find_peer","req_id":"r2","version":1,"peer_id":")" + names.peer_b + "\"}")}});
  WriteRecords(dir, "refusals",
               {{0, Bytes(R"({"op":"ping","req_id":"r1","version":2})")},
                {0, Bytes(R"({"op":"find_peer","req_id":"r2","peer_id":"x"})")},
                {0, Bytes("not json")},
                {0, Bytes(R"({"op":"frobnicate","req_id":"r3","version":1})")}});

  // A's own record, stored and found again. Its age is the wall clock's (DhtRecordStore, DhtServer): signed now.
  const PeerRoutingRecord signed_record = SignedRecord(names.peer_a, names.ma_a, names.alice);
  pp::common::Object store;
  store.set("op", "store");
  store.set("req_id", "s1");
  store.set("version", int64_t{1});
  store.set("record", PeerRoutingRecordToObject(signed_record));
  WriteRecords(dir, "store_find",
               {{0, Json(store)},
                {0, Bytes(R"({"op":"find_peer","req_id":"f1","version":1,"peer_id":")" + names.peer_a + "\"}")}});
}

void DirectoryServer() {
  WriteRecords("directory_server", "list",
               {{0, Bytes(R"({"op":"ping","req_id":"r1","version":1})")},
                {0, Bytes(R"({"op":"list_mesh_nodes","req_id":"r2","version":1})")}});
  WriteRecords("directory_server", "refusals",
               {{0, Bytes(R"({"op":"list_mesh_nodes","req_id":"r1","version":2})")},
                {0, Bytes(R"({"op":"list_mesh_nodes","req_id":"r2"})")},
                {0, Bytes("[]")}});
}

void CircuitRelayServer(const PairNames& names) {
  WriteRecords("circuit_relay_server", "reserve", {{0, Bytes(R"({"v":1,"op":"reserve","timeout_ms":5000})")}});
  // A bridge to the stranger itself, as a carrier: what follows rides the tunnel to its Amp. The second lane holds a
  // reservation open beside it.
  const std::string bridge = R"({"v":1,"op":"bridge","target_peer_id":")" + names.peer_a + R"(","target_multiaddr":")" +
                             names.ma_a + R"(","target_protocol":")" + pp::amp::kAmpCircuitCarrierProtocolId +
                             R"(","standby_priority":"normal"})";
  WriteRecords("circuit_relay_server", "bridge", {{0, Bytes(bridge)}, {0, Bytes("bytes on the tunnel")}});
  WriteRecords("circuit_relay_server", "reserve_and_bridge",
               {{fuzz::kSpeakSecondLane, Bytes(R"({"v":1,"op":"reserve","timeout_ms":5000})")},
                {0, Bytes(bridge)},
                {0, Bytes("bytes on the tunnel")}});
  WriteRecords("circuit_relay_server", "refusals",
               {{0, Bytes(R"({"v":2,"op":"reserve","timeout_ms":5000})")},
                {fuzz::kSpeakNewChannel, Bytes(R"({"v":1,"op":"frobnicate"})")},
                {fuzz::kSpeakNewChannel, Bytes("{")}});
}

void MediaRelayServer(const PairNames& names) {
  using fuzz::kSpeakSecondLane;
  const std::string dir = "media_relay_server";
  const auto serve = &fuzz::ServeMediaRelay;
  Records records = {{0, Bytes(R"({"v":1,"op":"quote","call_id":"call-1","participants":2,"publishers":true})")}};
  WriteRecords(dir, "quote", records);
  const std::string quote_id = Field(Replay(serve, records), "quote_id");
  records.push_back({0, Bytes(R"({"v":1,"op":"accept","quote_id":")" + quote_id + "\"}")});
  WriteRecords(dir, "quote_accept", records);
  const std::string token = Field(Replay(serve, records), "session_token");
  records.push_back({0, Bytes(R"({"v":1,"op":"attach","session_token":")" + token +
                                 R"(","call_id":"call-1","auth":"call-1","data":true})")});
  records.push_back({0, Bytes(R"({"v":1,"op":"subscribe","want_down_bps":64000})")});
  MediaDataFrame frame;
  frame.stream_id = 1;
  frame.channel_id = 1;
  frame.seq = 1;
  frame.capture_ts = 960;
  frame.payload = {1, 2, 3, 4, 5, 6, 7, 8};
  records.push_back({kSpeakSecondLane, EncodeMediaDataFrame(frame)});
  frame.seq = 2;
  frame.mark = 1;
  records.push_back({kSpeakSecondLane, EncodeMediaDataFrame(frame)});
  records.push_back({0, Bytes(R"({"v":1,"op":"unsubscribe"})")});
  records.push_back({0, Bytes(R"({"v":1,"op":"detach"})")});
  WriteRecords(dir, "attach_media", records);
  if (quote_id.empty() || token.empty()) {
    std::fprintf(stderr, "media relay: no quote id or token in the answers (%s / %s)\n", quote_id.c_str(),
                 token.c_str());
    std::exit(1);
  }
  WriteRecords(dir, "refusals",
               {{0, Bytes(R"({"v":2,"op":"quote","call_id":"call-2","participants":2})")},
                {fuzz::kSpeakNewChannel, Bytes(R"({"v":1,"op":"attach","session_token":"s-guess","call_id":"c"})")},
                {kSpeakSecondLane, EncodeMediaDataFrame(frame)}});
  (void)names;
}

void PunchServer(const PairNames& names) {
  PunchOffer offer;
  offer.initiator_peer_id = names.peer_a;
  offer.addrs = {names.ma_a};
  offer.epoch_id = "ep-1";
  offer.window_ms = 500;
  PunchSync sync;
  sync.epoch_id = "ep-1";
  sync.peer_addrs = {names.ma_a};
  WriteRecords("punch_server", "offer_sync",
               {{0, Bytes(EncodePunchOffer(offer))}, {fuzz::kSpeakNewChannel, Bytes(EncodePunchSync(sync))}});
  PunchConnectRequest connect;
  connect.target_peer_id = names.peer_a;
  connect.addrs = {names.ma_a};
  WriteRecords("punch_server", "connect", {{0, Bytes(EncodePunchConnect(connect))}});
  WriteRecords("punch_server", "refusals",
               {{0, Bytes(R"({"v":2,"op":"offer","initiator_peer_id":"x","addrs":[],"epoch_id":"e"})")},
                {fuzz::kSpeakNewChannel, Bytes(R"({"v":1,"op":"frobnicate"})")},
                {fuzz::kSpeakNewChannel, Bytes("not json")}});
}

void DialBackServer(const PairNames& names) {
  WriteRecords("dial_back_server", "probe",
               {{0, Bytes(R"({"v":1,"op":"probe","target_multiaddrs":[")" + names.ma_a + R"("],"timeout_ms":2000})")}});
  WriteRecords("dial_back_server", "refusals",
               {{0, Bytes(R"({"v":2,"op":"probe","target_multiaddrs":[")" + names.ma_a + R"("],"timeout_ms":2000})")},
                {fuzz::kSpeakNewChannel, Bytes(R"({"v":1,"op":"probe","target_multiaddrs":["/dns4/x/udp/1"]})")},
                {fuzz::kSpeakNewChannel, Bytes(R"({"v":1,"op":"frobnicate"})")}});
}

// ---- group B: what the peers a node asks answer ----

void DhtClient(const PairNames& names) {
  const std::string dir = "dht_client";
  const std::string head = R"({"op":"find_peer_result","version":1,"participant":true,"peer_id":")" + names.peer_b + "\",";
  const PeerRoutingRecord own = SignedRecord(names.peer_b, names.ma_b, names.bob);
  WriteRecords(dir, "found", {{0, Bytes(head + R"("records":[)" + pp::common::DumpJson(PeerRoutingRecordToObject(own)) + "]}")}});
  WriteRecords(dir, "none", {{0, Bytes(head + R"("records":[]})")}});
  WriteRecords(dir, "refused", {{0, Bytes(R"({"op":"error","code":"rate_limited","message":"dht rate limited"})")}});
  // pp-specs' record vectors (the frozen form, a signed one, refusals), each as an answer's only record.
  const pp::common::Object vectors = Vectors("dht_record_vectors.json");
  if (const pp::common::Array* records = vectors.getArray("records")) {
    for (const pp::common::Value& item : records->elements) {
      const pp::common::Object* entry = pp::common::asObject(item);
      const pp::common::Object* record = entry ? entry->getObject("record") : nullptr;
      if (record) {
        WriteRecords(dir, "vector_" + entry->getString("name").value_or("record"),
                     {{0, Bytes(head + R"("records":[)" + pp::common::DumpJson(*record) + "]}")}});
      }
    }
  }
}

void DirectoryClient() {
  const std::string dir = "directory_client";
  const fuzz::Heard listed = Replay(&fuzz::ServeDirectory, {{0, Bytes(R"({"op":"list_mesh_nodes","req_id":"r","version":1})")}});
  if (listed.empty()) {
    std::fprintf(stderr, "directory: no answer\n");
    std::exit(1);
  }
  WriteRecords(dir, "served", {{0, Bytes(listed.front())}});
  WriteRecords(dir, "refused", {{0, Bytes(R"({"op":"error","code":"bad_version","message":"x","supported_versions":[1]})")}});
  // pp-specs' KEM binding vectors, each a row's keys.
  const pp::common::Object vectors = Vectors("kem_binding_vectors.json");
  if (const pp::common::Array* rows = vectors.getArray("receive")) {
    for (const pp::common::Value& item : rows->elements) {
      const pp::common::Object* entry = pp::common::asObject(item);
      if (!entry) {
        continue;
      }
      pp::common::Object row = *entry;
      row.set("entity_kind", "mesh_node");
      row.set("endpoints", pp::common::makeArray({}));
      WriteRecords(dir, "keys_" + entry->getString("name").value_or("row"),
                   {{0, Bytes(R"({"op":"list_mesh_nodes_result","version":1,"nodes":[)" + pp::common::DumpJson(row) + "]}")}});
    }
  }
}

void CircuitClient(const PairNames& names) {
  // The first byte picks what A asks (support/answered.h): 0 a reservation, 1 a bridge; the relay's answers follow.
  const auto with = [](const uint8_t ask, const Records& answers) {
    std::vector<uint8_t> input{ask};
    const std::vector<uint8_t> records = fuzz::JoinRecords(answers);
    input.insert(input.end(), records.begin(), records.end());
    return input;
  };
  const fuzz::Heard reserved = Replay(&fuzz::ServeCircuitRelay, {{0, Bytes(R"({"v":1,"op":"reserve","timeout_ms":5000})")}});
  if (reserved.empty()) {
    std::fprintf(stderr, "circuit: no answer\n");
    std::exit(1);
  }
  Write("circuit_client", "reserved", with(0, {{0, Bytes(reserved.front())}}));
  Write("circuit_client", "bridged",
        with(1, {{0, Bytes(R"({"v":1,"ok":true,"resolved_multiaddr":")" + names.ma_b + R"(","tiers":true})")},
                 {fuzz::kAnswerVerbatim, Bytes("bytes on the tunnel")}}));
  Write("circuit_client", "refused", with(1, {{0, Bytes(R"({"v":1,"ok":false,"code":"refused","error":"x"})")}}));
}

void MediaRelayClient() {
  const std::string dir = "media_relay_client";
  // A hop's real answers to a quote, an accept and an attach (the served target's seed), then a frame of media on the
  // data lane as the lane opens.
  const std::filesystem::path seed = g_root / "media_relay_server" / "attach_media";
  std::ifstream in(seed, std::ios::binary);
  const std::vector<uint8_t> input((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  fuzz::Heard heard;
  (void)fuzz::ServeMediaRelay(input, &heard);
  if (heard.size() < 3) {
    std::fprintf(stderr, "media relay: %zu answers\n", heard.size());
    std::exit(1);
  }
  Records answers;
  for (size_t i = 0; i < heard.size(); ++i) {
    // The attach's ack and what follows it (announcements) go out together.
    answers.push_back({i >= 2 && i + 1 < heard.size() ? fuzz::kAnswerMore : 0, Bytes(heard[i])});
  }
  MediaDataFrame frame;
  frame.stream_id = 1;
  frame.channel_id = 1;
  frame.seq = 1;
  frame.payload = {9, 8, 7};
  answers.push_back({fuzz::kAnswerSecondLane, EncodeMediaDataFrame(frame)});
  WriteRecords(dir, "attached", answers);
  WriteRecords(dir, "refused", {{0, Bytes(R"({"v":1,"ok":false,"code":"bad_version","error":"x","supported_versions":[1]})")}});
}

void PunchClients(const PairNames& names) {
  PunchCandidates candidates;
  candidates.peer_id = names.peer_b;
  candidates.addrs = {names.ma_b};
  candidates.nonce = "n-1";
  PunchSync sync;
  sync.epoch_id = "ep-1";
  sync.peer_addrs = {names.ma_b};
  PunchResult ok;
  ok.epoch_id = "ep-1";
  ok.ok = true;
  ok.winner_multiaddr = names.ma_b;
  PunchResult refused;
  refused.error = "punch: target endpoint unknown to introducer";
  WriteRecords("punch_client", "sync_result",
               {{fuzz::kAnswerMore, Bytes(EncodePunchSync(sync))}, {0, Bytes(EncodePunchResult(ok))}});
  WriteRecords("punch_client", "refused", {{0, Bytes(EncodePunchResult(refused))}});
  WriteRecords("punch_target", "candidates",
               {{0, Bytes(EncodePunchCandidates(candidates))}, {0, Bytes(EncodePunchResult(ok))}});
  WriteRecords("punch_target", "refused", {{0, Bytes(R"({"v":1,"op":"result","epoch_id":"","ok":false,"error":"x"})")}});
}

void DialBackClient(const PairNames& names) {
  const fuzz::Heard probed = Replay(&fuzz::ServeDialBack, {{0, Bytes(R"({"v":1,"op":"probe","target_multiaddrs":[")" +
                                                                      names.ma_a + R"("],"timeout_ms":2000})")}});
  if (probed.empty()) {
    std::fprintf(stderr, "dial-back: no answer\n");
    std::exit(1);
  }
  WriteRecords("dial_back_client", "probed", {{0, Bytes(probed.front())}});
  WriteRecords("dial_back_client", "refused",
               {{0, Bytes(R"({"v":1,"ok":false,"dialed":"","observed":"","code":"bad_version","supported_versions":[1],"error":"x"})")}});
}

} // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s <tests/fuzz>\n", argv[0]);
    return 2;
  }
  g_root = argv[1];
  const PairNames names = Names();
  DhtServer(names);
  DirectoryServer();
  CircuitRelayServer(names);
  MediaRelayServer(names);
  PunchServer(names);
  DialBackServer(names);
  DhtClient(names);
  DirectoryClient();
  CircuitClient(names);
  MediaRelayClient();
  PunchClients(names);
  DialBackClient(names);
  std::printf("%d seeds written\n", g_written);
  return 0;
}
