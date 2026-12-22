#include "answered.h"

#include "amp/L3/ChannelSession.h"
#include "common/ValueJson.h"
#include "mesh/dht/AmpDhtProtocol.h"
#include "mesh/discovery/AmpDirectoryProtocol.h"
#include "mesh/discovery/DirectoryTypes.h"
#include "mesh/l4/circuit/client/CircuitClientCoordinator.h"
#include "mesh/l4/media_relay/client/MediaRelayClientCoordinator.h"
#include "mesh/l4/shared/L4ProtocolIds.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"
#include "mesh/reachability/dial_back/DialBackTypes.h"
#include "mesh/reachability/dial_back/client/DialBackClient.h"
#include "mesh/reachability/punch/AmpPunchCoordinator.h"
#include "mesh/reachability/punch/PunchLogic.h"
#include "mesh/reachability/punch/PunchTypes.h"

#include "amp/link/Types.h"

#include <deque>
#include <utility>

namespace pp::mesh::fuzz {

struct Answers {
  struct Lane {
    std::deque<FuzzRecord> records;
  };
  std::vector<Lane> lanes;
  std::vector<std::shared_ptr<pp::amp::ChannelSession>> sessions;
};

namespace {

std::vector<uint8_t> Answer(const FuzzRecord& record, const std::string& req_id) {
  std::vector<uint8_t> bytes(record.bytes.begin(), record.bytes.end());
  if (req_id.empty() || (record.flags & kAnswerVerbatim)) {
    return bytes;
  }
  auto object = pp::common::TryParseObject(std::string(bytes.begin(), bytes.end()));
  if (!object) {
    return bytes;
  }
  object->set("req_id", req_id);
  const std::string json = pp::common::DumpJson(*object);
  return {json.begin(), json.end()};
}

/** Sends the lane's next record (and those kAnswerMore runs on to); ends the channel when none is left or asked. */
void SendNext(Answers::Lane& lane, pp::amp::ChannelSession& session, const std::string& req_id) {
  while (!lane.records.empty()) {
    const FuzzRecord record = lane.records.front();
    lane.records.pop_front();
    (void)session.Send(Answer(record, req_id));
    if (record.flags & kAnswerClose) {
      session.Close();
      return;
    }
    if (!(record.flags & kAnswerMore)) {
      return;
    }
  }
  session.Close();
}

std::vector<FuzzRecord> Records(const std::span<const uint8_t> input, const size_t max_records = 16) {
  return SplitRecords(input.data(), input.size(), max_records);
}

} // namespace

std::shared_ptr<Answers> AnswerWith(pp::amp::AmpRuntime& at, const std::vector<SpeakLane>& lanes,
                                    const std::vector<FuzzRecord>& records) {
  auto answers = std::make_shared<Answers>();
  answers->lanes.resize(lanes.size());
  for (const FuzzRecord& record : records) {
    const size_t lane = (record.flags & kAnswerSecondLane) && lanes.size() > 1 ? 1 : 0;
    answers->lanes[lane].records.push_back(record);
  }
  for (size_t i = 0; i < lanes.size(); ++i) {
    const SpeakLane lane = lanes[i];
    // The handler lives as long as the runtime; it holds the answers weakly, and they go with the target's input.
    std::weak_ptr<Answers> weak = answers;
    at.SetProtocolHandler(
        lane.protocol_id,
        [&at, weak, i, policy = lane.policy](pp::amp::LinkHandle link, const std::string&, const uint32_t channel_id) {
          auto held = weak.lock();
          if (!held) {
            return;
          }
          pp::amp::ChannelPolicy bound = policy;
          bound.read_once = false;
          auto slot = std::make_shared<std::weak_ptr<pp::amp::ChannelSession>>();
          auto session = at.BindChannel(link, channel_id, bound, [weak, i, slot](Roe<std::vector<uint8_t>> frame) {
            auto answers = weak.lock();
            auto session = slot->lock();
            if (!answers || !session || !frame) {
              return false;
            }
            std::string req_id;
            if (auto request = pp::common::TryParseObject(std::string(frame->begin(), frame->end()))) {
              req_id = request->getString("req_id").value_or("");
            }
            SendNext(answers->lanes[i], *session, req_id);
            return true;
          });
          if (!session) {
            return;
          }
          *slot = session;
          held->sessions.push_back(session);
          if (i == 1) {
            SendNext(held->lanes[i], *session, {}); // the second lane speaks first (a hop's media to its member)
          }
        });
  }
  return answers;
}

void PumpUntil(test::AmpMeshHarness& pair, const bool& done, const size_t rounds) {
  for (size_t round = 0; round < rounds && !done; ++round) {
    pair.PumpBoth();
  }
}

void AskDht(const std::span<const uint8_t> input) {
  auto pair = MakeFuzzPair();
  auto answers = AnswerWith(*pair->runtime_b, {SpeakLane{kDhtProtocolId}}, Records(input));
  AmpDhtProtocol client(*pair->runtime_a, {}, FuzzDhtClocks(*pair));
  AmpDhtProtocolConfig config;
  config.local_peer_id = pair->peer_id_a;
  config.listen_multiaddrs = {pair->ma_a};
  config.device_signing_secret = pair->alice.ml_dsa_secret_key;
  config.device_signing_public = pair->alice.ml_dsa_public_key;
  config.query_peer_keys = {"server"};
  config.participate = false;
  client.Configure(config);
  client.Start();
  bool done = false;
  client.FindPeer(pair->peer_id_b, [&done](AmpDhtProtocol::FindPeerRoe) { done = true; });
  PumpUntil(*pair, done);
  client.Stop();
}

void AskDirectory(const std::span<const uint8_t> input) {
  auto pair = MakeFuzzPair();
  auto answers = AnswerWith(*pair->runtime_b, {SpeakLane{kDirectoryProtocolId}}, Records(input));
  AmpDirectoryProtocol client(*pair->runtime_a);
  AmpDirectoryProtocolConfig config;
  config.local_peer_id = pair->peer_id_a;
  config.query_peer_keys = {"server"};
  client.Configure(config);
  client.Start();
  bool done = false;
  client.ListMeshNodesAsync([&done](AmpDirectoryProtocol::ListRoe) { done = true; });
  PumpUntil(*pair, done);
  client.Stop();
}

void AskCircuitRelay(const std::span<const uint8_t> input) {
  auto pair = MakeFuzzPair();
  // The first byte says what A asks: even, a reservation; odd, a bridge (to B itself, as a carrier).
  const bool bridge = !input.empty() && (input[0] & 1);
  const auto records = Records(input.empty() ? input : input.subspan(1));
  auto answers = AnswerWith(*pair->runtime_b,
                            {SpeakLane{kCircuitRelayProtocolId, pp::amp::CircuitTunnelChannelPolicy()}}, records);
  CircuitClientCoordinator client(*pair->runtime_a);
  client.Start();
  bool done = false;
  const auto finished = [&done](CircuitClientCoordinator::BridgeRoe) { done = true; };
  if (bridge) {
    CircuitBridgeTarget target;
    target.target_peer_id = pair->peer_id_b;
    target.target_protocol = pp::amp::kAmpCircuitCarrierProtocolId;
    (void)client.StartBridge("server", target, {}, {}, finished);
  } else {
    (void)client.StartReserve("server", finished);
  }
  PumpUntil(*pair, done);
  Pump(*pair, 50); // what the relay sends after its ack
  client.Stop();
}

void AskMediaRelay(const std::span<const uint8_t> input) {
  auto pair = MakeFuzzPair();
  auto answers = AnswerWith(*pair->runtime_b,
                            {SpeakLane{kMediaRelayProtocolId, pp::amp::MediaRelayClientChannelPolicy()},
                             SpeakLane{kMediaRelayDataProtocolId, pp::amp::MediaRelayDataChannelPolicy()}},
                            Records(input, 24));
  MediaRelayClientCoordinator client(*pair->runtime_a);
  client.Start();
  MediaRelayQuoteRequest request;
  request.session_id = "call-fuzz";
  request.participants = 2;
  request.data = true;
  request.publishers = true;
  bool done = false;
  (void)client.StartQuote("server", request, [&](MediaRelayRoe<MediaRelayQuote> quote) {
    if (!quote) {
      done = true;
      return;
    }
    (void)client.StartAttach(
        "server", quote->quote_id, "call-fuzz", "call-fuzz", [](MediaDataFrame) {},
        [&done](MediaRelayRoe<MediaRelayAttachResult>) { done = true; });
  });
  PumpUntil(*pair, done);
  if (client.IsAttached()) {
    (void)client.Subscribe(1, 1);
    Pump(*pair, 100); // the hop's session frames and media
    client.Detach();
  }
  Pump(*pair, 5);
  client.Stop();
}

void AskPunch(const std::span<const uint8_t> input) {
  auto pair = MakeFuzzPair();
  auto answers = AnswerWith(*pair->runtime_b, {SpeakLane{kAmpPunchProtocolId}}, Records(input));
  AmpPunchCoordinator punch(*pair->runtime_a);
  punch.SetLocalCandidateAddrs({pair->ma_a});
  punch.Start();
  bool done = false;
  punch.TryColdPunchAsync("server", pair->peer_id_b, {pair->ma_a}, [&done](auto) { done = true; }, 500);
  PumpUntil(*pair, done);
  punch.Stop();
}

void AskPunchTarget(const std::span<const uint8_t> input) {
  auto pair = MakeFuzzPair();
  // B introduces; A asks it to reach A itself, and A's punch protocol is the target's that answers B.
  AmpPunchCoordinator introducer(*pair->runtime_b);
  introducer.SetLocalCandidateAddrs({pair->ma_b});
  introducer.Start();
  auto answers = AnswerWith(*pair->runtime_a, {SpeakLane{kAmpPunchProtocolId}}, Records(input));
  PunchConnectRequest connect;
  connect.target_peer_id = pair->peer_id_a;
  connect.addrs = {pair->ma_a};
  connect.window_ms = 500;
  const std::string ask = EncodePunchConnect(connect);
  const std::vector<uint8_t> first = JoinRecords({{0, std::vector<uint8_t>(ask.begin(), ask.end())}});
  (void)SpeakRecords(*pair, {SpeakLane{kAmpPunchProtocolId}}, SplitRecords(first.data(), first.size()), nullptr, 200);
  introducer.Stop();
}

void AskDialBack(const std::span<const uint8_t> input) {
  auto pair = MakeFuzzPair();
  auto answers = AnswerWith(*pair->runtime_b, {SpeakLane{kDialBackProtocolId}}, Records(input));
  DialBackClient client(*pair->runtime_a);
  client.Start();
  bool done = false;
  client.ProbeAsync("server", {pair->ma_a}, [&done](DialBackClient::ProbeRoe) { done = true; }, 2000);
  PumpUntil(*pair, done);
  client.Stop();
}

} // namespace pp::mesh::fuzz
