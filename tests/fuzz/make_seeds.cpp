// Writes the fuzz targets' seeds (README.md): `pp_mesh_fuzz_seeds <tests/fuzz>`. A served protocol's seed is what a
// client says, and where a request needs what the server answered (a quote's id, a session's token), the seed grows by
// replay: the target's own run (support/served.h) of the seed so far gives the answer the next request names. The same
// bytes come out every run, but a DHT record's age is read from the wall clock (README.md).

#include "support/fuzz_records.h"
#include "support/mesh_fuzz_host.h"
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
  pp::amp::MshIdentity alice;
};

PairNames Names() {
  auto pair = fuzz::MakeFuzzPair();
  return {pair->peer_id_a, pair->peer_id_b, pair->ma_a, pair->ma_b, pair->alice};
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
  PeerRoutingRecord record;
  record.peer_id = names.peer_a;
  record.seq = 1;
  record.ttl_seconds = 3600;
  record.issued_at = static_cast<int64_t>(std::time(nullptr));
  record.multiaddrs = {names.ma_a};
  auto signed_record = SignPeerRoutingRecord(record, names.alice.ml_dsa_secret_key);
  if (!signed_record) {
    std::fprintf(stderr, "cannot sign the record\n");
    std::exit(1);
  }
  signed_record->public_key_b64 = PeerRoutingPublicKeyB64(names.alice.ml_dsa_public_key).valueOr("");
  pp::common::Object store;
  store.set("op", "store");
  store.set("req_id", "s1");
  store.set("version", int64_t{1});
  store.set("record", PeerRoutingRecordToObject(*signed_record));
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
  std::printf("%d seeds written\n", g_written);
  return 0;
}
