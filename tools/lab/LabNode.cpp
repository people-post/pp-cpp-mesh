// pp-mesh-lab-node: one mesh node for the mesh's lab (pp-dude capability-repos CR031, NETWORK_LAYERS § The mesh's own
// lab). A MeshHost on a real UDP socket that serves an echo protocol, and on commands read from stdin reaches a peer
// (direct, punched or relayed), echoes over it and reports its operator snapshot. One JSON object per line in and
// out, so a scenario driver can run it in a network namespace and assert on what it says.
//
//   pp-mesh-lab-node [--port N] [--relay] [--seed <multiaddr>]... [--introducer <multiaddr>]...
//   --seed: a bootstrap seed that relays (rendezvous, seed, introducer); --introducer: one that only introduces punches.
//
// In:  {"cmd":"register","peer":"<PeerId>","multiaddr":"..."}
//      {"cmd":"reach","peer":"<PeerId>","timeout_ms":30000}
//      {"cmd":"echo","peer":"<PeerId>","count":20,"timeout_ms":10000}
//      {"cmd":"park","timeout_ms":15000}   (park on a bootstrap seed, as a callee does)
//      {"cmd":"warm","peer":"<PeerId>"}     (keep the link up while idle, as a product holds one)
//      {"cmd":"snapshot"}   {"cmd":"quit"}
// Out: {"event":"ready","peer_id":...,"listen":[...]}, then one answer per command (`"event"` names it; `"ok"`).

#include "amp/L3/ChannelPolicy.h"
#include "amp/link/MeshRuntime.h"
#include "amp/link/ProtocolPort.h"
#include "common/Value.h"
#include "common/ValueJson.h"
#include "common/metrics/MetricsRegistry.h"
#include "crypto/MlDsa.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/MeshHost.h"
#include "mesh/reach/PeerReachCoordinator.h"

#include <sodium.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pp::common::Object;

constexpr const char* kEchoProtocol = "/pp-mesh-lab/echo/1";

std::mutex out_mu;

void Emit(const Object& line) {
  std::lock_guard lock(out_mu);
  std::cout << pp::common::DumpJson(line) << std::endl;
}

Object Event(const std::string& name) {
  Object o;
  o.set("event", name);
  return o;
}

void Fail(const std::string& event, const std::string& message) {
  Object o = Event(event);
  o.set("ok", false);
  o.set("error", message);
  Emit(o);
}

struct Options {
  uint16_t port = 0;
  bool relay = false;
  std::vector<std::string> seeds;
  std::vector<std::string> introducers;
};

bool ParseArgs(int argc, char** argv, Options& out) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--port" && i + 1 < argc) {
      out.port = static_cast<uint16_t>(std::atoi(argv[++i]));
    } else if (arg == "--relay") {
      out.relay = true;
    } else if (arg == "--seed" && i + 1 < argc) {
      out.seeds.emplace_back(argv[++i]);
    } else if (arg == "--introducer" && i + 1 < argc) {
      out.introducers.emplace_back(argv[++i]);
    } else {
      std::cerr
          << "usage: pp-mesh-lab-node [--port N] [--relay] [--seed <multiaddr>]... [--introducer <multiaddr>]...\n";
      return false;
    }
  }
  return true;
}

/** "/.../p2p/<PeerId>" → PeerId. */
std::string PeerIdOf(const std::string& multiaddr) {
  const auto at = multiaddr.rfind("/p2p/");
  return at == std::string::npos ? std::string{} : multiaddr.substr(at + 5);
}

class LabNode {
public:
  explicit LabNode(Options options) : options_(std::move(options)) {}

  bool Start() {
    auto keys = pp::crypto::MlDsa::GenerateKeyPair();
    if (!keys) {
      Fail("ready", "keygen: " + keys.error().message);
      return false;
    }
    pp::mesh::MeshHostConfig config;
    config.mesh_enabled = true;
    config.amp_udp_port = options_.port;
    config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
    config.host.device_ml_dsa_public_key = std::move(keys->public_key);
    config.host_circuit_relay = options_.relay;
    config.bootstrap_peers = options_.seeds;
    if (auto started = host_.Start(config); !started) {
      Fail("ready", "mesh start: " + started.error().message);
      return false;
    }

    // Serve the echo protocol: each frame goes back on the channel it came on.
    port_ = host_.Amp()->Runtime().Port(kEchoProtocol, pp::amp::BulkChannelPolicy());
    port_->Serve([held = held_](pp::amp::PortChannel channel) {
      std::weak_ptr<pp::amp::ChannelSession> weak = channel.session;
      channel.session->SetFrameHandler([weak](pp::Roe<std::vector<uint8_t>> body) {
        if (auto session = weak.lock(); session && body) {
          (void)session->Send(std::move(body.value()));
        }
        return true;
      });
      std::lock_guard lock(held->mu);
      held->sessions.push_back(std::move(channel.session));
    });

    // Reach: the mesh's connectivity with this node's seeds as every role (park, seed, introducer).
    connectivity_.SetDeps(pp::mesh::MeshConnectivityDeps{[this]() { return &host_; }, [](const std::string&) {},
                                                         [this](const std::string& key, const std::string& multiaddr) {
                                                           (void)host_.RegisterEndpoint(key, multiaddr);
                                                         }});
    pp::mesh::MeshHopPolicy policy;
    for (const auto& seed : options_.seeds) {
      pp::mesh::MeshHopCandidate hop;
      hop.peer_id = PeerIdOf(seed);
      hop.multiaddr = seed;
      hop.affinity = pp::mesh::MeshHopAffinity::OrgSeed;
      hop.advertises_circuit_relay = true;
      hop.roles = pp::mesh::kReachRoleRendezvous | pp::mesh::kReachRoleSeed | pp::mesh::kReachRoleIntroducer;
      policy.candidates.push_back(std::move(hop));
    }
    for (const auto& introducer : options_.introducers) {
      pp::mesh::MeshHopCandidate hop;
      hop.peer_id = PeerIdOf(introducer);
      hop.multiaddr = introducer;
      hop.affinity = pp::mesh::MeshHopAffinity::OrgSeed;
      hop.roles = pp::mesh::kReachRoleIntroducer;
      policy.candidates.push_back(std::move(hop));
    }
    connectivity_.SetHopPolicy(std::move(policy));
    connectivity_.Wire();
    if (auto* dial = connectivity_.Dial()) {
      for (const auto& hop : options_.seeds) {
        (void)dial->RegisterEndpoint(PeerIdOf(hop), hop);
      }
      for (const auto& hop : options_.introducers) {
        (void)dial->RegisterEndpoint(PeerIdOf(hop), hop);
      }
    }
    reach_ = std::make_unique<pp::mesh::PeerReachCoordinator>(pp::mesh::PeerReachPorts{
        connectivity_.Dial(), connectivity_.CircuitReach(), connectivity_.Lane(),
        [this]() { return host_.AdvertisedListenMultiaddrs(); }, [this]() { return host_.Amp()->Runtime().NowMs(); }});
    // As comms' calls do (CallMediaPlane): a reach parks on a bootstrap seed before its circuit, and dials a same-LAN
    // peer's private address first (H010).
    reach_->SetSeedParkAwait(
        [rendezvous = &connectivity_.Rendezvous()](std::function<void(bool)> done, const int timeout_ms) {
          rendezvous->EnsureBootstrapSeedParkedAsync(std::move(done), timeout_ms);
        });

    Object ready = Event("ready");
    ready.set("ok", true);
    ready.set("peer_id", host_.LocalPeerId());
    auto listen = std::make_shared<pp::common::Array>();
    for (const auto& ma : host_.AdvertisedListenMultiaddrs()) {
      listen->elements.emplace_back(ma);
    }
    ready.set("listen", pp::common::Value(listen));
    Emit(ready);
    return true;
  }

  /** The product's order (pp-dude ProductStackHarness, THREADING.md § Shutdown order). */
  void Stop() {
    host_.RunOnLane([this]() { reach_.reset(); }); // its state and steps live on the lane
    port_.reset();
    connectivity_.InvalidateAsyncOps();
    host_.AbortInflightCircuitRequests();
    host_.Stop();
    connectivity_.ResetAfterMeshStop();
    connectivity_.Clear();
    std::lock_guard lock(held_->mu);
    held_->sessions.clear();
  }

  /** One command line; false on quit. */
  bool Handle(const std::string& line) {
    auto parsed = pp::common::ParseObject(line);
    if (!parsed) {
      Fail("error", "not a JSON object: " + line);
      return true;
    }
    const Object& cmd = *parsed;
    const std::string name = cmd.getString("cmd").value_or("");
    if (name == "quit") {
      return false;
    }
    if (name == "register") {
      Register(cmd);
    } else if (name == "reach") {
      Reach(cmd);
    } else if (name == "echo") {
      Echo(cmd);
    } else if (name == "warm") {
      port_->Warm(cmd.getString("peer").value_or(""));
      Object o = Event("warm");
      o.set("ok", true);
      Emit(o);
    } else if (name == "park") {
      Park(cmd);
    } else if (name == "snapshot") {
      Snapshot();
    } else {
      Fail("error", "unknown command: " + name);
    }
    return true;
  }

private:
  struct Held {
    std::mutex mu;
    std::vector<std::shared_ptr<pp::amp::ChannelSession>> sessions;
  };

  void Register(const Object& cmd) {
    const auto peer = cmd.getString("peer").value_or("");
    const auto multiaddr = cmd.getString("multiaddr").value_or("");
    // Through the mesh's dial registry, as a product registers: the reach reads its addresses there.
    auto* dial = connectivity_.Dial();
    auto registered = dial ? dial->RegisterEndpoint(peer, multiaddr) : host_.RegisterEndpoint(peer, multiaddr);
    Object o = Event("register");
    o.set("ok", static_cast<bool>(registered));
    if (!registered) {
      o.set("error", registered.error().message);
    }
    Emit(o);
  }

  /** Reach `peer` and say how the link came about (direct, punched, relayed). Waits for the answer. */
  void Reach(const Object& cmd) {
    const auto peer = cmd.getString("peer").value_or("");
    const auto timeout = std::chrono::milliseconds(cmd.getNonNegInt("timeout_ms").value_or(30000));
    auto answer = std::make_shared<std::promise<pp::mesh::PeerReachCoordinator::ReachRoe>>();
    auto future = answer->get_future();
    const auto began = std::chrono::steady_clock::now();
    auto lane = connectivity_.Lane();
    if (!lane) {
      Fail("reach", "no mesh lane");
      return;
    }
    lane->Post([this, peer, answer]() {
      pp::mesh::PeerReachRequest request;
      request.keys = {peer};
      reach_->Ensure(std::move(request),
                     [answer](pp::mesh::PeerReachCoordinator::ReachRoe r) { answer->set_value(std::move(r)); });
    });
    if (future.wait_for(timeout) != std::future_status::ready) {
      Fail("reach", "no answer in time");
      return;
    }
    const auto result = future.get();
    Object o = Event("reach");
    o.set("peer", peer);
    o.set("ms",
          static_cast<int64_t>(
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count()));
    o.set("ok", static_cast<bool>(result));
    if (result) {
      o.set("kind", pp::mesh::PeerLinkKindName(result->kind));
      o.set("reused", result->reused_link);
    } else {
      o.set("error", result.error().message);
    }
    Emit(o);
  }

  /** Open the echo protocol to `peer`, send `count` frames, and count those that came back. */
  void Echo(const Object& cmd) {
    const auto peer = cmd.getString("peer").value_or("");
    const auto count = static_cast<int>(cmd.getNonNegInt("count").value_or(20));
    const auto timeout = std::chrono::milliseconds(cmd.getNonNegInt("timeout_ms").value_or(10000));
    struct Tally {
      std::mutex mu;
      std::condition_variable cv;
      int received = 0;
    };
    auto tally = std::make_shared<Tally>();
    auto opened = std::make_shared<std::promise<pp::amp::PortOpenRoe>>();
    auto opened_future = opened->get_future();
    port_->Open(peer, timeout,
                {[tally](pp::Roe<std::vector<uint8_t>> body) {
                   if (body) {
                     std::lock_guard lock(tally->mu);
                     ++tally->received;
                     tally->cv.notify_all();
                   }
                   return true;
                 },
                 {}},
                [opened](pp::amp::PortOpenRoe r) { opened->set_value(std::move(r)); });
    if (opened_future.wait_for(timeout + 1s) != std::future_status::ready) {
      Fail("echo", "the open did not answer");
      return;
    }
    auto channel = opened_future.get();
    if (!channel) {
      Object o = Event("echo");
      o.set("ok", false);
      o.set("error", channel.error().message);
      o.set("code", static_cast<int64_t>(channel.error().GetCode()));
      Emit(o);
      return;
    }
    // The channel is the io lane's (the driver thread's): send on it there, never from this (stdin) thread.
    auto session = std::move(channel->session);
    host_.RunOnLane([&session, count]() {
      for (int i = 0; i < count; ++i) {
        std::string text = "lab " + std::to_string(i);
        (void)session->Send(std::vector<uint8_t>(text.begin(), text.end()));
      }
    });
    int received = 0;
    {
      // Released before anything takes the lane's lock: the frame handler takes the two the other way round.
      std::unique_lock lock(tally->mu);
      tally->cv.wait_for(lock, timeout, [&] { return tally->received >= count; });
      received = tally->received;
    }
    Object o = Event("echo");
    o.set("ok", received >= count);
    o.set("sent", static_cast<int64_t>(count));
    o.set("received", static_cast<int64_t>(received));
    o.set("relayed", host_.Amp()->Runtime().SnapshotByPeerId(peer).transport == pp::amp::TransportClass::Carrier);
    Emit(o);
    host_.RunOnLane([&session]() {
      session->Close();
      session.reset(); // its last reference goes on the lane too
    });
  }

  /** Park on a bootstrap seed (a reservation on its relay): what makes this node reachable through a circuit. */
  void Park(const Object& cmd) {
    const int timeout_ms = static_cast<int>(cmd.getNonNegInt("timeout_ms").value_or(15000));
    auto parked = std::make_shared<std::promise<bool>>();
    auto future = parked->get_future();
    auto lane = connectivity_.Lane();
    if (!lane) {
      Fail("park", "no mesh lane");
      return;
    }
    lane->Post([this, parked, timeout_ms]() {
      connectivity_.Rendezvous().EnsureBootstrapSeedParkedAsync([parked](bool ok) { parked->set_value(ok); },
                                                                timeout_ms);
    });
    Object o = Event("park");
    if (future.wait_for(std::chrono::milliseconds(timeout_ms) + 5s) != std::future_status::ready) {
      o.set("ok", false);
      o.set("error", "no answer in time");
    } else {
      o.set("ok", future.get());
    }
    Emit(o);
  }

  void Snapshot() {
    const auto snap = host_.OperatorSnapshot();
    Object o = Event("snapshot");
    o.set("ok", snap.running);
    o.set("links", static_cast<int64_t>(snap.links));
    o.set("rx_datagrams", static_cast<int64_t>(snap.datagrams.rx_datagrams));
    o.set("tx_datagrams", static_cast<int64_t>(snap.datagrams.tx_datagrams));
    o.set("circuit_relay", snap.serving.circuit_relay);
    if (snap.circuit_relay) {
      o.set("bridges", static_cast<int64_t>(snap.circuit_relay->active_bridges));
      o.set("reservations", static_cast<int64_t>(snap.circuit_relay->reservations));
    }
    if (snap.parked_relays) {
      o.set("parked_relays", static_cast<int64_t>(*snap.parked_relays));
    }
    Emit(o);
  }

  Options options_;
  pp::mesh::MeshHost host_{pp::mesh::MeshExecutors{}, pp::MetricsRegistry::Global()};
  pp::mesh::MeshConnectivity connectivity_;
  std::unique_ptr<pp::mesh::PeerReachCoordinator> reach_;
  std::shared_ptr<pp::amp::ProtocolPort> port_;
  std::shared_ptr<Held> held_ = std::make_shared<Held>();
};

} // namespace

int main(int argc, char** argv) {
  Options options;
  if (!ParseArgs(argc, argv, options) || sodium_init() < 0) {
    return 2;
  }
  LabNode node(options);
  if (!node.Start()) {
    return 1;
  }
  std::string line;
  while (std::getline(std::cin, line)) {
    if (line.empty()) {
      continue;
    }
    if (!node.Handle(line)) {
      break;
    }
  }
  node.Stop();
  return 0;
}
