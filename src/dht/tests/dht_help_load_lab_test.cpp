// A lab, run by hand (docs/DHT.md § 8.8): one helper at the starting limits, eight askers each keeping a walk in
// flight for a minute, over 150 hosts taking part with an 80 ms round trip, a share of them gone. For each of the
// helper's Amp settings it prints what share of the helped walks' asks the helper refused itself and how the walks
// ended. Not part of the suite (DISABLED_; about 5 minutes):
//   pp_mesh_dht_test --gtest_also_run_disabled_tests --gtest_filter='DhtHelpLoadLab.*'
#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "amp/link/LinkEvents.h"
#include "common/ValueJson.h"
#include "crypto/MlDsa.h"
#include "crypto/PeerId.h"
#include "mesh/dht/AmpDhtProtocol.h"
#include "mesh/dht/DhtTypes.h"
#include "mesh/testing/delayed_datagram_io.h"
#include "mesh/testing/mesh_harness_support.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

constexpr size_t kStartingInFlight = DhtHelpLimits{}.in_flight;

/** The helper's Amp settings for a run (0: Amp's). */
struct LabTune {
  /** The helper's max_concurrent_dials and dial_timeout. */
  size_t dial_cap = 0;
  int64_t dial_timeout_ms = 0;
};

struct LabNode {
  std::unique_ptr<pp::amp::AmpStack> stack;
  std::unique_ptr<AmpDhtProtocol> dht;
  pp::amp::MshIdentity identity;
  std::string peer_id;
  std::string ma;
  bool gone = false;
  pp::amp::AmpRuntime& Runtime() { return stack->Runtime(); }
};

/** One asker keeping one walk ask in flight at a time. */
struct LabAsker {
  LabNode node;
  std::shared_ptr<pp::amp::ChannelSession> session;
  bool waiting = false;
  uint64_t ask_id = 0;
  int64_t next_ask_ms = 0;
  int64_t asked_ms = 0;
};

struct Ended {
  size_t found = 0;
  size_t missed = 0;       // walked: true, no record
  size_t unfinished = 0;   // at the deadline
  size_t not_walked = 0;   // walked: false otherwise (nobody answered, or one of the closest refused here)
  size_t rate_limited = 0; // the help limits refused at the door; the asker waits retry_after_ms
  size_t refused = 0;      // no answer: the link to the helper dropped, or anything else
};

struct Lab {
  static constexpr int64_t kStepMs = 5;
  static constexpr int64_t kHalfRttMs = 40;
  std::shared_ptr<pp::adp::VirtualClock> clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub = pp::adp::MemoryDatagramIo::MakeHub();
  std::vector<LabNode> nodes;
  std::vector<LabAsker> askers;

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
      if (tune.dial_cap > 0) {
        c.max_concurrent_dials = tune.dial_cap;
      }
      if (tune.dial_timeout_ms > 0) {
        c.dial_timeout = std::chrono::milliseconds(tune.dial_timeout_ms);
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

  void StartDht(LabNode& node, const LabNode* seed, const bool help, const DhtHelpLimits limits = {}) {
    node.dht = std::make_unique<AmpDhtProtocol>(node.Runtime(), AmpDhtProtocol::WorkerPost{},
                                                DhtClocks{.steady_ms = [c = clock] { return c->NowMs(); }});
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = node.peer_id;
    cfg.listen_multiaddrs = {node.ma};
    cfg.device_signing_secret = node.identity.ml_dsa_secret_key;
    cfg.device_signing_public = node.identity.ml_dsa_public_key;
    if (seed) {
      (void)node.Runtime().RegisterEndpoint(seed->peer_id, seed->ma);
      cfg.query_peer_keys = {seed->peer_id};
    }
    cfg.participate = true;
    cfg.help = help;
    cfg.help_limits = limits;
    cfg.help_priority = [](const std::string&) { return DhtHelpPriority::Known; };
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
    for (LabAsker& asker : askers) {
      asker.node.Runtime().Pump();
      asker.node.Runtime().Tick();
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
  }
};

// 150 hosts taking part, each on its own /24 (the dial pace counts networks), the helper among them; then a share of
// them gone, their dials unanswered, as for a stale table. Eight askers on their own /24s each keep one walk in flight
// for a minute, toward live hosts' records the helper does not hold, waiting out `retry_after_ms` when refused.
void RunLab(const double gone_share, const size_t in_flight, const LabTune tune, const uint32_t seed) {
  constexpr size_t kHosts = 150;
  constexpr size_t kAskers = 8;
  constexpr int64_t kRunMs = 60'000;
  DhtHelpLimits limits;
  limits.in_flight = in_flight;
  limits.strangers_in_flight = std::min(limits.strangers_in_flight, in_flight);
  limits.network_in_flight = std::min(limits.network_in_flight, in_flight);
  Lab lab;
  lab.nodes.resize(kHosts);
  for (size_t i = 0; i < kHosts; ++i) {
    ASSERT_TRUE(lab.MakeNode(
        lab.nodes[i],
        pp::adp::IpEndpoint::V4(10, static_cast<uint8_t>(100 + i / 100), static_cast<uint8_t>(i % 100), 10, 1000),
        i == 1 ? tune : LabTune{}));
  }
  lab.StartDht(lab.nodes[0], nullptr, false);
  for (size_t i = 1; i < kHosts; ++i) {
    lab.StartDht(lab.nodes[i], &lab.nodes[0], i == 1, limits);
    lab.PumpUntil([] { return false; }, 40); // started one by one, as hosts join
  }
  LabNode& helper = lab.nodes[1];
  lab.PumpUntil([&] { return helper.dht->RoutingTable().Size() >= 40; }, 6000);
  for (size_t i = 0; i < 2000; ++i) { // publishes and refreshes settle
    lab.Pump();
  }
  std::mt19937 rng(seed);
  std::vector<size_t> others;
  for (size_t i = 0; i < kHosts; ++i) {
    if (i != 1) {
      others.push_back(i);
    }
  }
  std::shuffle(others.begin(), others.end(), rng);
  const size_t gone = static_cast<size_t>(gone_share * static_cast<double>(others.size()));
  for (size_t i = 0; i < gone; ++i) {
    lab.nodes[others[i]].gone = true;
  }
  std::vector<std::string> targets;
  for (size_t i = gone; i < others.size(); ++i) {
    // Only records the helper doesn't hold: those it would answer at once, with no walk.
    if (!helper.dht->LocalRecord(lab.nodes[others[i]].peer_id)) {
      targets.push_back(lab.nodes[others[i]].peer_id);
    }
  }
  ASSERT_GE(targets.size(), kAskers);
  // The helper starts cold: links from building the table have gone, so its walks dial.
  for (size_t i = 0; i < 1500; ++i) {
    lab.Pump();
  }
  const size_t table = helper.dht->RoutingTable().Size();

  lab.askers.resize(kAskers);
  for (size_t a = 0; a < kAskers; ++a) {
    ASSERT_TRUE(
        lab.MakeNode(lab.askers[a].node, pp::adp::IpEndpoint::V4(10, static_cast<uint8_t>(10 + a), 0, 1, 1000)));
    ASSERT_TRUE(static_cast<bool>(lab.askers[a].node.Runtime().RegisterEndpoint(helper.peer_id, helper.ma)));
  }
  // An asker's link to the helper that drops while its ask waits, as either end saw it, with Amp's reason.
  std::map<std::string, size_t> drops;
  const auto on_drop = [&](const char* end, const pp::amp::LinkEvent& event, LabAsker& asker) {
    if (event.kind != pp::amp::LinkEvent::Kind::Dropped || !asker.waiting) {
      return;
    }
    const std::string key = std::string(end) + ":" + pp::amp::LinkDropReasonName(event.reason);
    ++drops[key];
    std::fprintf(stderr,
                 "LAB drop %s at %lld ms into the ask: link %llu/%u %s, was_connected=%d, last_rx %lld ms ago, "
                 "keepalive %u ms\n",
                 key.c_str(), static_cast<long long>(lab.clock->NowMs() - asker.asked_ms),
                 static_cast<unsigned long long>(event.handle.id.value), event.handle.generation,
                 event.outbound ? "outbound" : "inbound", static_cast<int>(event.was_connected),
                 static_cast<long long>(event.last_rx_age_ms), event.keepalive_interval_ms);
  };
  helper.Runtime().AddLinkEventListener([&](const pp::amp::LinkEvent& event) {
    for (LabAsker& asker : lab.askers) {
      if (event.peer_id == asker.node.peer_id) {
        on_drop("helper", event, asker);
      }
    }
  });
  for (LabAsker& asker : lab.askers) {
    asker.node.Runtime().AddLinkEventListener([&](const pp::amp::LinkEvent& event) {
      if (event.peer_id == helper.peer_id) {
        on_drop("asker", event, asker);
      }
    });
  }
  const DhtOpsStats before = helper.dht->Stats();
  const pp::amp::PeerLinkCapStats caps_before = helper.Runtime().CapStats();
  Ended ended;
  size_t next_target = 0;
  size_t sent = 0;
  // Each ask's callbacks act only while that ask is the asker's current one (`ask_id`).
  const auto finish = [&ended](LabAsker& asker, const uint64_t id, size_t Ended::* counter) {
    if (asker.waiting && asker.ask_id == id) {
      asker.waiting = false;
      ++(ended.*counter);
    }
  };
  const auto read_answer = [&](LabAsker& asker, const uint64_t id, const Roe<std::vector<uint8_t>>& frame) {
    const auto reply =
        frame ? common::TryParseObject(std::string(frame->begin(), frame->end())) : std::optional<common::Object>{};
    if (reply && reply->getString("op").value_or("") == "error" &&
        reply->getString("code").value_or("") == "rate_limited") {
      asker.next_ask_ms = lab.clock->NowMs() + reply->getIf<int64_t>("retry_after_ms").value_or(1000);
      finish(asker, id, &Ended::rate_limited);
      return;
    }
    if (!reply || reply->getString("op").value_or("") != "find_peer_result") {
      finish(asker, id, &Ended::refused);
      return;
    }
    const common::Array* records = reply->getArray("records");
    if (records && !records->elements.empty()) {
      finish(asker, id, &Ended::found);
    } else if (reply->getIf<bool>("unfinished").value_or(false)) {
      finish(asker, id, &Ended::unfinished);
    } else if (reply->getIf<bool>("walked").value_or(false)) {
      finish(asker, id, &Ended::missed);
    } else {
      finish(asker, id, &Ended::not_walked);
    }
  };
  const auto ask = [&](LabAsker& asker) {
    pp::amp::AmpRuntime& rt = asker.node.Runtime();
    const uint64_t id = ++asker.ask_id;
    asker.waiting = true;
    asker.asked_ms = lab.clock->NowMs();
    const std::string target = targets[next_target++ % targets.size()];
    ++sent;
    pp::amp::ChannelPolicy policy = pp::amp::ControlJsonChannelPolicy(std::chrono::milliseconds(kHelpedAskTimeoutMs));
    policy.read_once = false;
    const std::string helper_id = helper.peer_id;
    rt.EnsureAssociation(helper_id, [&, id, target, policy, helper_id](pp::amp::LinkRoe assoc) {
      if (!assoc) {
        finish(asker, id, &Ended::refused);
        return;
      }
      rt.OpenChannel(
          helper_id, kDhtProtocolId, policy, [&, id, target, policy, helper_id](const pp::amp::ChannelRoe& channel) {
            if (!channel) {
              finish(asker, id, &Ended::refused);
              return;
            }
            const uint32_t channel_id = *channel;
            rt.AwaitChannelOpen(helper_id, channel_id, std::chrono::milliseconds(10000),
                                [&, id, target, policy, helper_id, channel_id](const pp::amp::ChannelOpenRoe& opened) {
                                  if (!opened || asker.ask_id != id) {
                                    finish(asker, id, &Ended::refused);
                                    return;
                                  }
                                  asker.session = rt.BindChannel(
                                      helper_id, channel_id, policy,
                                      [&, id](Roe<std::vector<uint8_t>> frame) {
                                        read_answer(asker, id, frame);
                                        return false;
                                      },
                                      [&, id](const pp::amp::ChannelEnd&) { finish(asker, id, &Ended::refused); });
                                  if (!asker.session) {
                                    finish(asker, id, &Ended::refused);
                                    return;
                                  }
                                  common::Object request;
                                  request.set("op", "find_peer");
                                  request.set("req_id", "lab");
                                  request.set("version", int64_t{kDhtWireVersion});
                                  request.set("peer_id", target);
                                  request.set("walk", true);
                                  const std::string body = common::DumpJson(request);
                                  (void)asker.session->Send(std::vector<uint8_t>(body.begin(), body.end()));
                                });
          });
    });
  };
  const int64_t start_ms = lab.clock->NowMs();
  while (lab.clock->NowMs() - start_ms < kRunMs) {
    for (LabAsker& asker : lab.askers) {
      if (!asker.waiting && asker.session) {
        asker.session->Close();
        asker.session.reset();
      }
      if (!asker.waiting && lab.clock->NowMs() >= asker.next_ask_ms) {
        ask(asker);
      }
    }
    lab.Pump();
  }
  const DhtOpsStats after = helper.dht->Stats();
  const pp::amp::PeerLinkCapStats caps = helper.Runtime().CapStats();
  const uint64_t asks = after.help_asks - before.help_asks;
  const uint64_t refused_here = after.help_asks_refused_here - before.help_asks_refused_here;
  std::printf(
      "LAB dial_cap=%zu dial_timeout_ms=%lld gone=%.0f%% table=%zu | sent=%zu asks=%llu refused_here=%llu "
      "(%.0f%%: yielded %llu, paced %llu) | found=%zu missed=%zu unfinished=%zu not_walked=%zu not_looked=%llu "
      "rate_limited=%zu no_answer=%zu\n",
      tune.dial_cap, static_cast<long long>(tune.dial_timeout_ms), gone_share * 100, table, sent,
      static_cast<unsigned long long>(asks), static_cast<unsigned long long>(refused_here),
      asks ? 100.0 * static_cast<double>(refused_here) / static_cast<double>(asks) : 0.0,
      static_cast<unsigned long long>(caps.yielding_dials_refused - caps_before.yielding_dials_refused),
      static_cast<unsigned long long>(after.help_dials_paced - before.help_dials_paced), ended.found, ended.missed,
      ended.unfinished, ended.not_walked,
      static_cast<unsigned long long>(after.help_walks_not_looked - before.help_walks_not_looked), ended.rate_limited,
      ended.refused);
  lab.Stop();
}

TEST(DhtHelpLoadLab, DISABLED_EightAskersAtTheStartingLimits) {
  ASSERT_GE(sodium_init(), 0);
  // Amp's own (a dial cap of 6, so 4 yielding dials at once; an unanswered dial held 8 s), then the helper's dials
  // given up sooner, and more of them.
  for (const LabTune tune : {LabTune{6, 8000}, LabTune{6, 1000}, LabTune{26, 8000}, LabTune{26, 1000}}) {
    for (const double gone : {0.0, 0.25, 0.5}) {
      RunLab(gone, kStartingInFlight, tune, 7);
    }
  }
}

} // namespace
} // namespace pp::mesh
