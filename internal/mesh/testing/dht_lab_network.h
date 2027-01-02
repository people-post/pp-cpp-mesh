#pragma once

// The hosts of the DHT labs run by hand (docs/DHT.md § 8.8): Amp stacks on one virtual clock, each datagram delayed
// by half an 80 ms round trip, pumped together in 5 ms steps.
#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "crypto/MlDsa.h"
#include "crypto/PeerId.h"
#include "mesh/dht/AmpDhtProtocol.h"
#include "mesh/dht/DhtTypes.h"
#include "mesh/host/AmpLinkConfig.h"
#include "mesh/testing/delayed_datagram_io.h"
#include "mesh/testing/mesh_harness_support.h"

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pp::mesh::lab {

/** A host's Amp settings for a run (0: Amp's). */
struct LabTune {
  /** Its max_concurrent_dials and dial_timeout. */
  size_t dial_cap = 0;
  int64_t dial_timeout_ms = 0;
  /** Its max_links. */
  size_t max_links = 0;
  /** Its link settings are the serving-node preset's (MakeMeshLinkConfig(ServingNode)), as a node runs; else a desktop's. */
  bool serving = false;
};

struct LabNode {
  std::unique_ptr<pp::amp::AmpStack> stack;
  std::unique_ptr<AmpDhtProtocol> dht;
  pp::amp::MshIdentity identity;
  std::string peer_id;
  std::string ma;
  /** Not pumped: its datagrams go unanswered, as a host that went away. */
  bool gone = false;
  pp::amp::AmpRuntime& Runtime() { return stack->Runtime(); }
};

struct LabNetwork {
  static constexpr int64_t kStepMs = 5;
  static constexpr int64_t kHalfRttMs = 40;
  std::shared_ptr<pp::adp::VirtualClock> clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub = pp::adp::MemoryDatagramIo::MakeHub();
  /** The hosts taking part. */
  std::vector<LabNode> nodes;
  /** Pumped after them: askers, scripted helpers. */
  std::vector<LabNode*> others;

  bool MakeNode(LabNode& node, const pp::adp::IpEndpoint addr, const LabTune tune = {}) {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    if (!keys) {
      return false;
    }
    node.identity.ml_dsa_secret_key = std::move(keys->secret_key);
    node.identity.ml_dsa_public_key = std::move(keys->public_key);
    auto peer_id = crypto::PeerIdFromMlDsaPublicKey(node.identity.ml_dsa_public_key);
    if (!peer_id) {
      return false;
    }
    auto io = std::make_shared<test::DelayedDatagramIo>(std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr), clock,
                                                        kHalfRttMs);
    auto stack = test::MakeHarnessStack(io, clock, node.identity, *peer_id, [tune](pp::amp::PeerLinkConfig& c) {
      if (tune.serving) {
        c = MakeMeshLinkConfig(MeshRole::ServingNode);
      }
      if (tune.dial_cap > 0) {
        c.max_concurrent_dials = tune.dial_cap;
      }
      if (tune.dial_timeout_ms > 0) {
        c.dial_timeout = std::chrono::milliseconds(tune.dial_timeout_ms);
      }
      if (tune.max_links > 0) {
        c.max_links = tune.max_links;
      }
    });
    auto ma = pp::amp::FormatAdpMultiaddr(addr, *peer_id);
    if (!stack || !ma) {
      return false;
    }
    node.stack = std::move(*stack);
    node.peer_id = *peer_id;
    node.ma = *ma;
    node.Runtime().SetAcceptInbound(true);
    node.Runtime().Start();
    return true;
  }

  /** The node's identity and listen address, and `seed` as its one query peer (none: no seed). */
  static AmpDhtProtocolConfig BaseConfig(LabNode& node, const LabNode* seed) {
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = node.peer_id;
    cfg.listen_multiaddrs = {node.ma};
    cfg.device_signing_secret = node.identity.ml_dsa_secret_key;
    cfg.device_signing_public = node.identity.ml_dsa_public_key;
    if (seed) {
      (void)node.Runtime().RegisterEndpoint(seed->peer_id, seed->ma);
      cfg.query_peer_keys = {seed->peer_id};
    }
    return cfg;
  }

  void StartDht(LabNode& node, const AmpDhtProtocolConfig& cfg) {
    node.dht = std::make_unique<AmpDhtProtocol>(node.Runtime(), AmpDhtProtocol::WorkerPost{},
                                                DhtClocks{.steady_ms = [c = clock] { return c->NowMs(); }});
    node.dht->Configure(cfg);
    node.dht->Start();
  }

  void Pump() {
    clock->Advance(kStepMs);
    for (LabNode& node : nodes) {
      if (!node.gone) {
        node.Runtime().Pump();
        node.Runtime().Tick();
      }
    }
    for (LabNode* node : others) {
      if (!node->gone) {
        node->Runtime().Pump();
        node->Runtime().Tick();
      }
    }
  }

  void PumpUntil(const std::function<bool()>& done, const size_t rounds) {
    for (size_t i = 0; i < rounds && !done(); ++i) {
      Pump();
    }
  }

  void Stop() {
    for (LabNode& node : nodes) {
      if (node.dht) {
        node.dht->Stop();
      }
    }
    for (LabNode* node : others) {
      if (node->dht) {
        node->dht->Stop();
      }
    }
  }
};

} // namespace pp::mesh::lab
