// pp-mesh-lab-node: one mesh node for the mesh's lab (tools/lab/README.md). A MeshHost on a real UDP socket that
// serves an echo protocol, and on commands read from stdin reaches a peer (direct, punched or relayed), echoes over it
// and reports its operator snapshot. One JSON object per line in and out, so a scenario driver can run it in a network
// namespace and assert on what it says.
//
//   pp-mesh-lab-node [--port N] [--relay] [--map] [--seed <multiaddr>]... [--introducer <multiaddr>]...
//   --seed: a bootstrap seed that relays (rendezvous, seed, introducer); --introducer: one that only introduces punches.
//   --map: a serving host that climbs (projects/home-reach): probes its reach and maps on its router.
//   --advertise <multiaddr>: an address the operator configured (MeshHostConfig::advertise_multiaddrs).
//   --dht: take part in the DHT (docs/DHT.md § 2: serve it, publish its record, walk lookups), as an always-on node;
//          it climbs (its reach probed), so its record publishes the address a dial-back verified.
//   --dht-k N: the DHT's k (MeshDhtConfig::k_bucket_size); a small k makes lookups walk in a lab of a few nodes.
//
// In:  {"cmd":"register","peer":"<PeerId>","multiaddr":"..."}
//      {"cmd":"reach","peer":"<PeerId>","timeout_ms":30000}
//      {"cmd":"echo","peer":"<PeerId>","count":20,"timeout_ms":10000}
//      {"cmd":"port_echo","peer":"<PeerId>","count":20,"timeout_ms":45000}   (the mesh's port: reach + open in one)
//      {"cmd":"port_open","peer":"<PeerId>","timeout_ms":45000}   (the same, the channel held for port_send)
//      {"cmd":"port_send","count":20,"timeout_ms":10000}   {"cmd":"port_close"}
//      {"cmd":"upgrade","peer":"<PeerId>","timeout_ms":20000}   (punch a relayed peer direct, the circuit's relay
//                                                                introducing, as a relayed call does)
//      {"cmd":"park","timeout_ms":15000}   (park on a bootstrap seed, as a callee does)
//      {"cmd":"warm","peer":"<PeerId>"}     (keep the link up while idle, as a product holds one)
//      {"cmd":"snapshot"}   {"cmd":"quit"}
//      {"cmd":"reachability"}   (the last climb's verdict: path, reason, address, relays, mapping; `probing` while one
//                                runs)
//      {"cmd":"relays","peer":"<PeerId>","relays":["<PeerId>",...]}   (the relays a peer names, as its row would say)
//      {"cmd":"climb"}          (climb again now)
//      {"cmd":"stall","peer":"<PeerId>","ms":8000}   (send the peer a reliable frame, then hold the IO lane `ms`, as a
//                                                 suspended app or a long task on the lane does; answered at once)
//      {"cmd":"path","peer":"<PeerId>"}   (the path figures of this node's links to the peer: its congestion limit, its
//                                          queueing delay, its smoothed round trip)
//      {"cmd":"dht_find","peer":"<PeerId>","timeout_ms":20000}   (the peer's record from the DHT: its addresses, and
//                                                                 whether this node held it already)
//      {"cmd":"dht_status"}   (the DHT's operator status: contacts, publishes, records held)
// Out: {"event":"ready","peer_id":...,"listen":[...]}, then one answer per command (`"event"` names it; `"ok"`).

#include "amp/L3/ChannelPolicy.h"
#include "mesh/host/MeshHostInternal.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/ProtocolPort.h"
#include "common/ThreadExecutor.h"
#include "common/Value.h"
#include "common/ValueJson.h"
#include "common/metrics/MetricsRegistry.h"
#include "crypto/MlDsa.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/connectivity/MeshPort.h"
#include "mesh/host/MeshHost.h"
#include "mesh/reach/PeerReachCoordinator.h"

#include <sodium.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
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
  bool map = false;
  bool dht = false;
  int dht_k = 0; // 0: the default
  std::vector<std::string> advertise;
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
    } else if (arg == "--map") {
      out.map = true;
    } else if (arg == "--dht") {
      out.dht = true;
    } else if (arg == "--dht-k" && i + 1 < argc) {
      out.dht_k = std::atoi(argv[++i]);
    } else if (arg == "--advertise" && i + 1 < argc) {
      out.advertise.emplace_back(argv[++i]);
    } else if (arg == "--seed" && i + 1 < argc) {
      out.seeds.emplace_back(argv[++i]);
    } else if (arg == "--introducer" && i + 1 < argc) {
      out.introducers.emplace_back(argv[++i]);
    } else {
      std::cerr << "usage: pp-mesh-lab-node [--port N] [--relay] [--map] [--dht] [--dht-k N] [--advertise "
                   "<multiaddr>]... [--seed <multiaddr>]... [--introducer <multiaddr>]...\n";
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
    config.host.device_ml_dsa_private_key = keys->secret_key;
    config.host.device_ml_dsa_public_key = keys->public_key;
    config.services.circuit_relay = options_.relay;
    config.services.dht = options_.dht;
    config.role = options_.relay || options_.map || options_.dht ? pp::mesh::MeshRole::ServingNode
                                                                 : pp::mesh::MeshRole::Desktop; // said (v12)
    config.bootstrap_peers = options_.seeds;
    // A node that takes part in the DHT climbs as an always-on node does: the address its record publishes is one a
    // dial-back verified (AdvertisedAddresses), never an interface's public address taken on its word.
    config.start_reachability_probe = options_.map || options_.dht;
    config.router_mapping = options_.map;
    config.advertise_multiaddrs = options_.advertise;
    if (auto started = host_.Start(config); !started) {
      Fail("ready", "mesh start: " + started.error().message);
      return false;
    }
    if (options_.dht) {
      // As a node that takes part configures it (docs/DHT.md § 4.7): its signing keys, its k; the mesh fills in the
      // query peers (the seeds), the addresses it publishes and the gate.
      pp::mesh::AmpDhtProtocolConfig dht;
      dht.local_peer_id = host_.LocalPeerId();
      dht.device_signing_secret = std::move(keys->secret_key);
      dht.device_signing_public = std::move(keys->public_key);
      if (options_.dht_k > 0) {
        dht.tunables.k_bucket_size = options_.dht_k;
      }
      dht.participate = true;
      host_.ConfigureAmpDht(std::move(dht));
      host_.RefreshAmpDhtHosting(true);
    }

    // Serve the echo protocol: each frame goes back on the channel it came on.
    port_ = pp::mesh::MeshHostInternal::Amp(host_)->Runtime().Port(kEchoProtocol, pp::amp::BulkChannelPolicy());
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
    reach_ = std::make_unique<pp::mesh::PeerReachCoordinator>(
        pp::mesh::PeerReachPorts{connectivity_.Dial(), connectivity_.CircuitReach(), connectivity_.Lane(),
                                 [this]() { return host_.AdvertisedListenMultiaddrs(); },
                                 [this]() { return pp::mesh::MeshHostInternal::Amp(host_)->Runtime().NowMs(); }});
    // As an app's calls do: a reach parks on a bootstrap seed before its circuit, and dials a same-LAN
    // peer's private address first (H010).
    reach_->SetSeedParkAwait(
        [rendezvous = &connectivity_.Rendezvous()](std::function<void(bool)> done, const int timeout_ms) {
          rendezvous->EnsureBootstrapSeedParkedAsync(std::move(done), timeout_ms);
        });
    // The mesh's port: the reach above and the open in one, wired by the mesh (what a product takes).
    mesh_port_ = connectivity_.Port(kEchoProtocol, pp::amp::BulkChannelPolicy());
    if (!mesh_port_) {
      Fail("ready", "no mesh port");
      return false;
    }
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

  /** The order a product stops in. */
  void Stop() {
    ClosePortChannel();
    host_.RunOnLane([this]() { reach_.reset(); }); // its state and steps live on the lane
    port_.reset();
    connectivity_.InvalidateAsyncOps(); // detaches the mesh port
    mesh_port_.reset();
    host_.AbortInflightCircuitRequests();
    host_.Stop();
    blocking_->Stop(); // after the mesh: what they run posts to it
    work_->Stop();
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
    } else if (name == "port_echo") {
      PortEcho(cmd);
    } else if (name == "port_open") {
      PortOpen(cmd);
    } else if (name == "port_send") {
      PortSend(cmd);
    } else if (name == "port_close") {
      ClosePortChannel();
      Object o = Event("port_close");
      o.set("ok", true);
      Emit(o);
    } else if (name == "upgrade") {
      Upgrade(cmd);
    } else if (name == "warm") {
      port_->Warm(cmd.getString("peer").value_or(""));
      Object o = Event("warm");
      o.set("ok", true);
      Emit(o);
    } else if (name == "park") {
      Park(cmd);
    } else if (name == "snapshot") {
      Snapshot();
    } else if (name == "reachability") {
      Reachability();
    } else if (name == "relays") {
      Relays(cmd);
    } else if (name == "stall") {
      Stall(cmd);
    } else if (name == "path") {
      Path(cmd);
    } else if (name == "dht_find") {
      DhtFind(cmd);
    } else if (name == "dht_status") {
      DhtStatus();
    } else if (name == "climb") {
      host_.StartReachabilityProbe();
      Object o = Event("climb");
      o.set("ok", true);
      Emit(o);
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

  /** The peer's record from the DHT (MeshHost::FindPeerRecord: a lookup, or the record this node holds). */
  void DhtFind(const Object& cmd) {
    const auto peer = cmd.getString("peer").value_or("");
    const auto timeout = std::chrono::milliseconds(cmd.getNonNegInt("timeout_ms").value_or(20000));
    auto answer = std::make_shared<std::promise<pp::mesh::MeshHost::PeerRecordRoe>>();
    auto future = answer->get_future();
    const auto began = std::chrono::steady_clock::now();
    host_.FindPeerRecord(peer, [answer](pp::mesh::MeshHost::PeerRecordRoe r) { answer->set_value(std::move(r)); });
    if (future.wait_for(timeout) != std::future_status::ready) {
      Fail("dht_find", "no answer in time");
      return;
    }
    const auto result = future.get();
    Object o = Event("dht_find");
    o.set("peer", peer);
    o.set("ms",
          static_cast<int64_t>(
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count()));
    o.set("ok", static_cast<bool>(result));
    if (result) {
      o.set("record_peer", result->record.peer_id);
      o.set("from_cache", result->from_cache);
      auto addrs = std::make_shared<pp::common::Array>();
      for (const auto& ma : result->record.multiaddrs) {
        addrs->elements.emplace_back(ma);
      }
      o.set("multiaddrs", pp::common::Value(addrs));
    } else {
      o.set("error", result.error().message);
    }
    Emit(o);
  }

  /** The DHT's operator status (MeshHost::DhtOpsStatusJson), its fields beside `event`. */
  void DhtStatus() {
    auto status = pp::common::ParseObject(host_.DhtOpsStatusJson());
    Object o = status ? *status : Object{};
    auto advertised = std::make_shared<pp::common::Array>();
    for (const auto& ma : host_.AdvertisedAddresses()) {
      advertised->elements.emplace_back(ma);
    }
    o.set("advertised", pp::common::Value(advertised)); // what its record publishes
    auto query_peers = std::make_shared<pp::common::Array>();
    for (const auto& key : host_.QueryPeerKeys()) {
      query_peers->elements.emplace_back(key);
    }
    o.set("query_peers", pp::common::Value(query_peers));
    o.set("event", std::string("dht_status"));
    o.set("ok", static_cast<bool>(status));
    Emit(o);
  }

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
    o.set("relayed", pp::mesh::MeshHostInternal::Amp(host_)->Runtime().SnapshotByPeerId(peer).transport ==
                         pp::amp::TransportClass::Carrier);
    Emit(o);
    host_.RunOnLane([&session]() {
      session->Close();
      session.reset(); // its last reference goes on the lane too
    });
  }

  /** Frames a channel's handler counted (the handler runs on the io lane). */
  struct Tally {
    std::mutex mu;
    std::condition_variable cv;
    int received = 0;

    /** Wait until `target` frames came; how many did. Holds only its own lock (never while taking the lane). */
    int WaitFor(const int target, const std::chrono::milliseconds within) {
      std::unique_lock lock(mu);
      cv.wait_for(lock, within, [&] { return received >= target; });
      return received;
    }
  };

  static pp::amp::PortHandlers CountingHandlers(const std::shared_ptr<Tally>& tally) {
    return {[tally](pp::Roe<std::vector<uint8_t>> body) {
              if (body) {
                std::lock_guard lock(tally->mu);
                ++tally->received;
                tally->cv.notify_all();
              }
              return true;
            },
            {}};
  }

  /** The link a channel is on, now: "direct", "punched", "relayed", or "gone" (it went). */
  std::string LinkKindOf(const std::string& peer, const pp::amp::LinkHandle link) {
    std::string kind = "gone";
    host_.RunOnLane([&]() {
      for (const auto& snap : pp::mesh::MeshHostInternal::Amp(host_)->Runtime().LinksOfPeer(peer)) {
        if (snap.handle == link) {
          kind = snap.transport == pp::amp::TransportClass::Carrier ? "relayed"
                 : snap.path_kind == pp::amp::LinkPathKind::Punched ? "punched"
                                                                    : "direct";
        }
      }
    });
    return kind;
  }

  /**
   * The mesh port's open (reach, then Amp's open by PeerId), waited for: the open by class (v11.3), with the port's
   * class and a plain reach request, so the answer says the link's kind.
   */
  pp::mesh::MeshPortOpenRoe OpenThroughMeshPort(const std::string& peer, const std::chrono::milliseconds timeout,
                                                pp::amp::PortHandlers handlers, int64_t& ms) {
    auto opened = std::make_shared<std::promise<pp::mesh::MeshPortOpenRoe>>();
    auto future = opened->get_future();
    const auto began = std::chrono::steady_clock::now();
    mesh_port_->Open(peer, pp::mesh::PeerReachRequest{}, mesh_port_->Policy().cls, timeout, std::move(handlers),
                     [opened](pp::mesh::MeshPortOpenRoe r) { opened->set_value(std::move(r)); });
    if (future.wait_for(timeout + 2s) != std::future_status::ready) {
      ms = -1;
      return pp::amp::PortOpenFailure::Of(pp::amp::PortOpenErr::Timeout, "lab: the mesh port did not answer");
    }
    ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
    return future.get();
  }

  static void SetOpenFailure(Object& o, const pp::mesh::MeshPortOpenRoe& opened) {
    o.set("ok", false);
    o.set("error", opened.error().message);
    o.set("code", static_cast<int64_t>(opened.error().GetCode()));
  }

  /** Send `count` frames on `session`, on the io lane (the channel is the driver thread's). */
  void SendFrames(const std::shared_ptr<pp::amp::ChannelSession>& session, const int count) {
    host_.RunOnLane([&session, count]() {
      for (int i = 0; i < count; ++i) {
        std::string text = "lab " + std::to_string(i);
        (void)session->Send(std::vector<uint8_t>(text.begin(), text.end()));
      }
    });
  }

  /** The whole thing through the mesh's port: reach + open in one, then `count` frames echoed. */
  void PortEcho(const Object& cmd) {
    const auto peer = cmd.getString("peer").value_or("");
    const auto count = static_cast<int>(cmd.getNonNegInt("count").value_or(20));
    const auto timeout = std::chrono::milliseconds(cmd.getNonNegInt("timeout_ms").value_or(45000));
    auto tally = std::make_shared<Tally>();
    int64_t ms = 0;
    auto opened = OpenThroughMeshPort(peer, timeout, CountingHandlers(tally), ms);
    Object o = Event("port_echo");
    o.set("ms", ms);
    if (!opened) {
      SetOpenFailure(o, opened);
      Emit(o);
      return;
    }
    auto session = std::move(opened.value().channel.session);
    const std::string kind = pp::mesh::PeerLinkKindName(opened.value().kind); // the open's own answer
    SendFrames(session, count);
    const int received = tally->WaitFor(count, 10s);
    o.set("ok", received >= count);
    o.set("sent", static_cast<int64_t>(count));
    o.set("received", static_cast<int64_t>(received));
    o.set("kind", kind);
    o.set("relayed", kind == "relayed");
    Emit(o);
    host_.RunOnLane([&session]() {
      session->Close();
      session.reset(); // its last reference goes on the lane too
    });
  }

  /** As port_echo's open, the channel kept (port_send, port_close): one held at a time. */
  void PortOpen(const Object& cmd) {
    ClosePortChannel();
    const auto peer = cmd.getString("peer").value_or("");
    const auto timeout = std::chrono::milliseconds(cmd.getNonNegInt("timeout_ms").value_or(45000));
    auto tally = std::make_shared<Tally>();
    int64_t ms = 0;
    auto opened = OpenThroughMeshPort(peer, timeout, CountingHandlers(tally), ms);
    Object o = Event("port_open");
    o.set("ms", ms);
    if (!opened) {
      SetOpenFailure(o, opened);
      Emit(o);
      return;
    }
    held_channel_ = HeldChannel{peer, opened.value().channel.link, std::move(opened.value().channel.session), tally};
    const std::string kind = pp::mesh::PeerLinkKindName(opened.value().kind); // the open's own answer
    o.set("ok", true);
    o.set("kind", kind);
    o.set("relayed", kind == "relayed");
    Emit(o);
  }

  /** `count` frames on the held channel; it says whether they came back and which link it is on now. */
  void PortSend(const Object& cmd) {
    const auto count = static_cast<int>(cmd.getNonNegInt("count").value_or(20));
    const auto timeout = std::chrono::milliseconds(cmd.getNonNegInt("timeout_ms").value_or(10000));
    if (!held_channel_) {
      Fail("port_send", "no channel held (port_open first)");
      return;
    }
    int before = 0;
    {
      std::lock_guard lock(held_channel_->tally->mu);
      before = held_channel_->tally->received;
    }
    SendFrames(held_channel_->session, count);
    const int received = held_channel_->tally->WaitFor(before + count, timeout) - before;
    const std::string kind = LinkKindOf(held_channel_->peer, held_channel_->link);
    Object o = Event("port_send");
    o.set("ok", received >= count);
    o.set("sent", static_cast<int64_t>(count));
    o.set("received", static_cast<int64_t>(received));
    o.set("kind", kind); // the link it opened on, as it is now ("gone" when that link went)
    o.set("relayed", kind == "relayed");
    Emit(o);
  }

  void ClosePortChannel() {
    if (!held_channel_) {
      return;
    }
    auto session = std::move(held_channel_->session);
    held_channel_.reset();
    host_.RunOnLane([&session]() {
      session->Close();
      session.reset();
    });
  }

  /** Punch toward a relayed peer with the circuit's relay introducing (a relayed call's upgrade). */
  void Upgrade(const Object& cmd) {
    const auto peer = cmd.getString("peer").value_or("");
    const auto timeout = std::chrono::milliseconds(cmd.getNonNegInt("timeout_ms").value_or(20000));
    auto answer = std::make_shared<std::promise<pp::mesh::PeerReachCoordinator::UpgradeRoe>>();
    auto future = answer->get_future();
    const auto began = std::chrono::steady_clock::now();
    reach_->UpgradeToDirect(
        peer, [answer](pp::mesh::PeerReachCoordinator::UpgradeRoe r) { answer->set_value(std::move(r)); });
    Object o = Event("upgrade");
    if (future.wait_for(timeout) != std::future_status::ready) {
      o.set("ok", false);
      o.set("error", "no answer in time");
      Emit(o);
      return;
    }
    const auto result = future.get();
    o.set("ms",
          static_cast<int64_t>(
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count()));
    o.set("ok", static_cast<bool>(result));
    if (!result) {
      o.set("error", result.error().message);
    }
    int64_t direct = 0;
    int64_t relayed = 0;
    host_.RunOnLane([&]() {
      for (const auto& snap : pp::mesh::MeshHostInternal::Amp(host_)->Runtime().LinksOfPeer(peer)) {
        ++(snap.transport == pp::amp::TransportClass::Carrier ? relayed : direct);
      }
    });
    o.set("direct_links", direct);
    o.set("relayed_links", relayed);
    Emit(o);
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

  /**
   * A reliable frame to the peer (a channel's open: its ack comes back at once), then the IO lane held `ms`: the ack
   * waits in the socket until the lane is back, as on a phone whose app was suspended.
   */
  void Stall(const Object& cmd) {
    const std::string peer = cmd.getString("peer").value_or("");
    const auto ms = std::chrono::milliseconds(cmd.getNonNegInt("ms").value_or(8000));
    auto lane = connectivity_.Lane();
    if (!lane || peer.empty()) {
      Fail("stall", "no mesh lane, or no peer");
      return;
    }
    pp::amp::AmpRuntime& runtime = pp::mesh::MeshHostInternal::Amp(host_)->Runtime();
    lane->Post([&runtime, lane, peer, ms]() {
      runtime.OpenChannel(peer, "/pp-lab/stall/1.0.0", pp::amp::BulkChannelPolicy(), [](pp::amp::ChannelRoe) {});
      lane->Post([ms]() { std::this_thread::sleep_for(ms); }); // after the open's own work on the lane
    });
    Object o = Event("stall");
    o.set("ok", true);
    Emit(o);
  }

  /** The path figures of this node's direct links to the peer (the first one found). */
  void Path(const Object& cmd) {
    const std::string peer = cmd.getString("peer").value_or("");
    pp::amp::AmpRuntime& runtime = pp::mesh::MeshHostInternal::Amp(host_)->Runtime();
    std::optional<pp::adp::ConnectionStats> stats;
    host_.RunOnLane([&]() {
      for (const auto& snap : runtime.LinksOfPeer(peer)) {
        if (snap.transport != pp::amp::TransportClass::Carrier && !stats) {
          stats = runtime.PublishedConnectionStats(snap.handle);
        }
      }
    });
    if (!stats) {
      Fail("path", "no direct link to the peer");
      return;
    }
    Object o = Event("path");
    o.set("ok", true);
    o.set("path_limit_bytes_per_s", static_cast<int64_t>(stats->path_limit_bytes_per_s));
    o.set("queue_delay_ms", stats->queue_delay_ms);
    o.set("srtt_ms", stats->srtt_ms);
    o.set("rtt_samples", static_cast<int64_t>(stats->rtt_samples));
    Emit(o);
  }

  void Reachability() {
    const pp::mesh::ReachabilitySnapshot snap = pp::mesh::MeshHostInternal::Reachability(host_).Snapshot();
    Object o = Event("reachability");
    o.set("ok", true);
    o.set("probing", pp::mesh::MeshHostInternal::Reachability(host_).IsProbing());
    o.set("status", pp::mesh::ReachabilityStatusKey(snap.status));
    o.set("path", pp::mesh::ReachPathKey(snap.verdict.path));
    o.set("reason", pp::mesh::ReachReasonKey(snap.verdict.reason));
    o.set("address", snap.verdict.address);
    o.set("mapping", pp::mesh::RouterMappingProtocolKey(snap.signals.mapping.protocol));
    o.set("external_ip", snap.signals.mapping.external_ip);
    o.set("external_port", static_cast<int64_t>(snap.signals.mapping.external_port));
    o.set("mapping_error", snap.signals.mapping.error);
    o.set("dial_back_error", snap.signals.dial_back_error);
    o.set("dial_back_unproven", snap.signals.dial_back_unproven);
    o.set("dial_back_dialed", snap.signals.dial_back_dialed);
    o.set("dial_back_observed", snap.signals.dial_back_observed);
    auto advertised = std::make_shared<pp::common::Array>();
    for (const std::string& ma : host_.AdvertisedAddresses()) {
      advertised->elements.emplace_back(ma);
    }
    o.set("advertised", pp::common::Value(advertised));
    auto relays = std::make_shared<pp::common::Array>();
    for (const std::string& relay : host_.AdvertisedRelays()) {
      relays->elements.emplace_back(relay);
    }
    o.set("relays", pp::common::Value(relays));
    Emit(o);
  }

  /** The relays `peer` names (HR005), as a product registers them from its row or link: a port's open tries them. */
  void Relays(const Object& cmd) {
    std::vector<std::string> relays;
    if (const pp::common::Array* named = cmd.getArray("relays")) {
      for (const pp::common::Value& relay : named->elements) {
        if (const auto text = pp::common::asString(relay)) {
          relays.push_back(*text);
        }
      }
    }
    connectivity_.RegisterPeerRelays(cmd.getString("peer").value_or(""), relays);
    Object o = Event("relays");
    o.set("ok", true);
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
  /**
   * Threads of the node's own, as a product gives its mesh: with none, work meant for them (UPnP discovery, seconds)
   * runs inline on the I/O lane, and the node goes deaf while it does.
   */
  std::shared_ptr<pp::ThreadExecutor> work_ = std::make_shared<pp::ThreadExecutor>();
  std::shared_ptr<pp::ThreadExecutor> blocking_ = std::make_shared<pp::ThreadExecutor>();
  pp::mesh::MeshHost host_{pp::mesh::MeshExecutors{.work = work_, .blocking = blocking_},
                           pp::MetricsRegistry::Global()};
  pp::mesh::MeshConnectivity connectivity_;
  std::unique_ptr<pp::mesh::PeerReachCoordinator> reach_;
  std::shared_ptr<pp::amp::ProtocolPort> port_;
  std::shared_ptr<pp::mesh::MeshPort> mesh_port_;
  struct HeldChannel {
    std::string peer;
    pp::amp::LinkHandle link;
    std::shared_ptr<pp::amp::ChannelSession> session;
    std::shared_ptr<Tally> tally;
  };
  /** port_open's channel (stdin thread; its session is used on the lane). */
  std::optional<HeldChannel> held_channel_;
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
