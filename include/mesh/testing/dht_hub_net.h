// A simulated network of full DHT hosts on one hub, on a virtual clock, for DHT tests: a host is an Amp stack
// with the DHT protocol, or a scripted server; Pump drives them all, and a host that went (Go) is heard by nobody.
#pragma once

#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "amp/link/InboundReply.h"
#include "common/SettledWait.h"
#include "common/ValueJson.h"
#include "crypto/MlDsa.h"
#include "mesh/dht/AmpDhtProtocol.h"
#include "mesh/dht/DhtKey.h"
#include "mesh/dht/DhtRecordCodec.h"
#include "mesh/dht/DhtTypes.h"
#include "mesh/testing/delayed_datagram_io.h"
#include "mesh/testing/mesh_harness_support.h"

#include <atomic>
#include <functional>
#include <map>
#include <stdexcept>
#include <memory>
#include <string>
#include <vector>

namespace pp::mesh::test {

/** A target nobody is: a walk for it asks the closest it can find. */
inline const std::string kNobody = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";

struct Node {
  std::unique_ptr<pp::amp::AmpStack> stack;
  std::unique_ptr<AmpDhtProtocol> dht;
  pp::amp::MshIdentity identity;
  std::string peer_id;
  std::string ma;
  pp::adp::IpEndpoint addr;
  std::vector<std::shared_ptr<pp::amp::ChannelSession>> sessions;
  /** Its datagram io on the hub (under the delay): Go drops everything it sends. */
  std::shared_ptr<pp::adp::MemoryDatagramIo> memory_io;
  pp::amp::AmpRuntime& Runtime() { return stack->Runtime(); }
};

struct Net {
  static constexpr int64_t kHalfRttMs = 10;
  std::shared_ptr<pp::adp::VirtualClock> clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub = pp::adp::MemoryDatagramIo::MakeHub();
  std::vector<std::unique_ptr<Node>> nodes;

  ~Net() {
    for (auto& node : nodes) {
      if (node->dht) {
        node->dht->Stop();
      }
      node->Runtime().RemoveProtocolHandler(kDhtProtocolId);
      node->sessions.clear();
    }
  }

  Node& Make(const pp::adp::IpEndpoint addr) {
    auto node = std::make_unique<Node>();
    auto keys = crypto::MlDsa::GenerateKeyPair();
    if (!keys) {
      throw std::runtime_error("dht hub net: no key pair");
    }
    node->identity.ml_dsa_secret_key = std::move(keys->secret_key);
    node->identity.ml_dsa_public_key = std::move(keys->public_key);
    node->peer_id = test::DeriveTestPeerId(node->identity.ml_dsa_public_key).valueOr("");
    node->memory_io = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr);
    auto io = std::make_shared<test::DelayedDatagramIo>(node->memory_io, clock, kHalfRttMs);
    auto stack = test::MakeHarnessStack(io, clock, node->identity, node->peer_id);
    if (!stack) {
      throw std::runtime_error("dht hub net: no stack: " + stack.error().message);
    }
    node->stack = std::move(*stack);
    node->ma = pp::amp::FormatAdpMultiaddr(addr, node->peer_id).valueOr("");
    node->addr = addr;
    node->Runtime().SetAcceptInbound(true);
    node->Runtime().Start();
    nodes.push_back(std::move(node));
    return *nodes.back();
  }

  struct Options {
    size_t k = DhtRoutingTable::kDefaultK;
    DhtLookupMode lookup = DhtLookupMode::QueryPeers;
    std::function<bool(const std::string&)> held_down;
    /** With DhtLookupMode::Helped: the hosts it asks to walk for it. */
    std::vector<std::string> helpers;
    /** It walks for askers that name it a helper (§ 8.4). */
    bool help = false;
  };

  void StartDht(Node& node, std::vector<std::string> listen, std::vector<std::string> query_peers,
                const Options& options) {
    node.dht = std::make_unique<AmpDhtProtocol>(node.Runtime(), AmpDhtProtocol::WorkerPost{},
                                                DhtClocks{.steady_ms = [c = clock] { return c->NowMs(); }});
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = node.peer_id;
    cfg.listen_multiaddrs = std::move(listen);
    cfg.device_signing_secret = node.identity.ml_dsa_secret_key;
    cfg.device_signing_public = node.identity.ml_dsa_public_key;
    cfg.query_peer_keys = std::move(query_peers);
    cfg.participate = true;
    cfg.lookup = options.lookup;
    cfg.tunables.k_bucket_size = static_cast<int>(options.k);
    cfg.helpers = options.helpers;
    cfg.help = options.help;
    if (options.held_down) {
      cfg.reach_held_down = options.held_down;
    }
    node.dht->Configure(cfg);
    node.dht->Start();
  }
  void StartDht(Node& node, std::vector<std::string> listen, std::vector<std::string> query_peers) {
    StartDht(node, std::move(listen), std::move(query_peers), Options{});
  }

  /**
   * A scripted DHT server on `node`: answers find_peer with no record and `hints` (peer → the address it names), and
   * ping with a pong, as a participant.
   */
  void Script(Node& node, std::map<std::string, std::string> hints) {
    Script(node, std::move(hints), std::make_shared<std::atomic<bool>>(true));
  }
  /** As above; while `finds` is false it reads a find_peer and answers nothing (a ping it still answers). */
  void Script(Node& node, std::map<std::string, std::string> hints, std::shared_ptr<std::atomic<bool>> finds) {
    const pp::amp::ChannelPolicy policy =
        pp::amp::InboundReplyPolicy(pp::amp::ControlJsonChannelPolicy(std::chrono::seconds(30)));
    pp::amp::AmpRuntime* rt = &node.Runtime();
    Node* at = &node;
    node.Runtime().SetProtocolHandler(
        kDhtProtocolId,
        [rt, at, policy, hints, finds](pp::amp::LinkHandle link, const std::string&, const uint32_t id) {
          auto holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
          *holder = rt->BindChannel(link, id, policy, [holder, at, hints, finds](Roe<std::vector<uint8_t>> frame) {
            if (!frame || !*holder) {
              return false;
            }
            const auto request = common::TryParseObject(std::string(frame->begin(), frame->end()));
            if (!request) {
              return false;
            }
            common::Object reply;
            const std::string op = request->getString("op").value_or("");
            reply.set("req_id", request->getString("req_id").value_or(""));
            reply.set("version", int64_t{kDhtWireVersion});
            reply.set("participant", true);
            if (op == "find_peer") {
              if (!finds->load()) {
                return true;
              }
              reply.set("op", "find_peer_result");
              reply.set("peer_id", request->getString("peer_id").value_or(""));
              reply.set("records", common::makeArray({}));
              std::vector<DhtCloserPeer> closer;
              for (const auto& [peer, addr] : hints) {
                closer.push_back({peer, addr});
              }
              reply.set("closer_peers", DhtCloserPeersToArray(closer));
            } else {
              reply.set("op", "pong");
              reply.set("peer_id", at->peer_id);
            }
            const std::string body = common::DumpJson(reply);
            (void)(*holder)->Send(std::vector<uint8_t>(body.begin(), body.end()));
            return true;
          });
          at->sessions.push_back(*holder);
        });
  }

  /** `node` goes: nothing it sends arrives anywhere from now on, so nobody hears it answer. */
  static void Go(Node& node) { node.memory_io->SetDropRate(1.0); }

  void Pump(const int64_t step_ms = 5) {
    clock->Advance(step_ms);
    for (auto& node : nodes) {
      (void)node->Runtime().Drive();
    }
  }
  void PumpFor(const int64_t ms, const int64_t step_ms = 5) {
    for (int64_t t = 0; t < ms; t += step_ms) {
      Pump(step_ms);
    }
  }
  void PumpUntil(const std::function<bool()>& done, const int64_t ms) {
    for (int64_t t = 0; t < ms && !done(); t += 5) {
      Pump();
    }
  }

  /** H walks toward `target` to its end; false if the walk did not end in 20 s. */
  bool Walk(Node& h, const std::string& target) {
    SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
    h.dht->FindPeer(target, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
    PumpUntil([&] { return wait.IsSettled(); }, 20'000);
    if (!wait.IsSettled()) {
      return false;
    }
    PumpFor(500);
    return true;
  }
};

inline pp::adp::IpEndpoint V4(const uint8_t a, const uint8_t b, const uint8_t c, const uint8_t d) {
  return pp::adp::IpEndpoint::V4(a, b, c, d, 1000);
}

inline std::string At(const pp::adp::IpEndpoint& endpoint, const std::string& peer_id) {
  return pp::amp::FormatAdpMultiaddr(endpoint, peer_id).valueOr("");
}

} // namespace pp::mesh::test
