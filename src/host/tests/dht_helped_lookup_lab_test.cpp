// Labs run by hand (docs/DHT.md § 8.7 item 5, § 8.8): hosts that look up only through helpers. 150 hosts take part,
// each on its own /24 with an 80 ms round trip, three of them helpers at the starting limits on the serving-node
// preset; a share of the others gone. Askers that do not take part look up only through the three (`Helped`), one
// lookup at a time, toward live hosts' records and toward PeerIds with no record; each no-record target is looked up
// again 20 s after its first answer, within the minute a miss is kept. Each run prints one LAB line. Not part of the
// suite (DISABLED_):
//   pp_mesh_host_test --gtest_also_run_disabled_tests --gtest_filter='DhtHelpedLookupLab.*'
// LAB_SEEDS (comma-separated choice seeds, default 1,2,3,4,5) and the case's other LAB_ variables narrow its loops. The
// hosts' PeerIds come from fresh ML-DSA keys in each run, so a seed fixes the choices (hosts gone, targets, the order of
// lookups), not the PeerIds. LAB_HELPERS_SERVING, LAB_HOSTS_SERVING, LAB_DIAL_CAP and LAB_NETWORK_PER_MINUTE set the
// helpers' settings in every case (RunLookupLab). § 8.8's tables, each case as it stands unless named here:
// - the honest mix: DISABLED_HostsThatLookUpOnlyThroughHelpers;
// - the worst asker: the same with LAB_NO_RECORD=1 LAB_ORDER=0 LAB_COLD=0 LAB_GONE=0, LAB_ASKERS at 5, 10, 20, 30, 40;
//   at a dial cap of 12 or 24, LAB_DIAL_CAP as well;
// - the bad helper: DISABLED_OneOfTheHelpersIsBad;
// - the flood: DISABLED_AFloodOfLookupsWithNoRecord; its second one-/24 row with LAB_FLOOD_ONE_NETWORK=1
//   LAB_NETWORK_PER_MINUTE=90 (the in-flight limit alone); at a dial cap of 12 or 24, LAB_DIAL_CAP;
// - askers behind one carrier: DISABLED_AskersBehindOneCarrier;
// - the cells at Amp's defaults (tried and not taken): LAB_HELPERS_SERVING=0.
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/InboundReply.h"
#include "amp/link/LinkEvents.h"
#include "common/ValueJson.h"
#include "crypto/Types.h"
#include "mesh/testing/dht_lab_network.h"
#include "mesh/dht/DhtNetwork.h"
#include "mesh/dht/DhtRecordCodec.h"
#include "mesh/l4/circuit/client/CircuitClientCoordinator.h"
#include "mesh/l4/circuit/serve/CircuitRelayServer.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

using lab::LabNetwork;
using lab::LabNode;

/** The third helper, when it is not sound (§ 8.8 the worst helper). */
enum class BadHelper {
  None,
  /** Gone: its dial unanswered. */
  Gone,
  /** Takes each walk ask and answers only at the walk's deadline, `unfinished`. */
  UnfinishedAtDeadline,
  /** Answers each walk ask at once with no record and `walked: true`, the record existing or not. */
  FalseNotFound,
};

const char* BadHelperName(const BadHelper bad) {
  switch (bad) {
    case BadHelper::None:
      return "none";
    case BadHelper::Gone:
      return "gone";
    case BadHelper::UnfinishedAtDeadline:
      return "unfinished";
    case BadHelper::FalseNotFound:
      return "false_not_found";
  }
  return "?";
}

struct LookupLabSetup {
  /** The share of the hosts taking part, helpers apart, gone. */
  double gone = 0;
  DhtHelperOrder order = DhtHelperOrder::InTurn;
  /** The share of first lookups toward a PeerId with no record. */
  double no_record = 0;
  /** Each asker's links to the helpers are dropped before each of its lookups (an app just started); else held up. */
  bool cold = false;
  BadHelper bad = BadHelper::None;
  size_t askers = 40;
  /** Each asker starts a lookup this often (one at a time: a lookup in flight delays the next). */
  int64_t every_ms = 30'000;
  /** The first this many askers share one /24; the others each have their own. */
  size_t one_network = 0;
  int64_t run_ms = 120'000;
  uint32_t seed = 1;
  /** Of the `askers`, the first this many the helpers know (help_priority Known); the rest are strangers. */
  size_t known = 0;
  /** Beside the `askers`: strangers that look up only PeerIds with no record, one each `flood_every_ms`. */
  size_t flooders = 0;
  int64_t flood_every_ms = 10'000;
  /** The flooders share one /24; else each has its own. */
  bool flood_one_network = false;
  /** The helpers' link settings are the serving-node preset's, as a node runs (else a desktop's), and so are every
   * other host's taking part with `hosts_serving`; askers keep a desktop's. */
  bool helpers_serving = true;
  bool hosts_serving = false;
  /** The helpers' max_links (0: their preset's). */
  size_t helper_max_links = 0;
  /** The helpers' max_concurrent_dials (0: their preset's; Amp's yielding headroom of 2 stays). */
  size_t helper_dial_cap = 0;
  /** The helpers' DhtHelpLimits::network_per_minute (0: its default, 45). At 90, the strangers' minute, only the
   * in-flight limit binds, since the limiter holds it within strangers_per_minute. */
  size_t network_per_minute = 0;
  /**
   * Beside the rest: a stranger on its own /24 that looks up records directly, one each `every_ms`, and relays this
   * many strangers, whose only links to the helpers are nested over carriers it opens on its own links to them. They
   * look up records as it does, or with `nested_flood` only PeerIds with no record, one each `flood_every_ms`.
   */
  size_t nested = 0;
  bool nested_flood = false;
  /**
   * A helper's yielding link to a host is dropped 1 s after the last helped ask opened on it: the lab's stand-in for
   * a helped walk's links let go at its answer (neither Amp nor the DHT has a setting for it).
   */
  bool drop_walk_links = false;
};

struct Outcomes {
  size_t lookups = 0;
  size_t found = 0;
  size_t not_found = 0;
  size_t timeout = 0;
  size_t nobody_answered = 0;
  size_t no_helpers = 0;
  /** Ended on a helper's `rate_limited` (ProtocolError, "rate_limited"). */
  size_t rate_limited = 0;
  size_t other = 0;
  /** The others, by error code and message. */
  std::map<std::string, size_t> others;
  /** Lookups that asked more than one helper, and that asked one helper twice (the ask again after `unfinished`). */
  size_t second_helper = 0;
  size_t asked_again = 0;
  /**
   * Lookups that met `rate_limited` at every helper they could ask: ended on a `rate_limited` answer, or `NoHelpers`
   * (every helper held, here only after its `rate_limited`).
   */
  size_t limited_everywhere = 0;
  std::vector<int64_t> ms;
  /** For each ask again after `unfinished`: how long it waited, to the next helper's ask or the lookup's end. */
  std::vector<int64_t> again_wait_ms;
};

struct Repeats {
  /** Repeats within 60 s of a first lookup that ended NotFound, and those that sent an ask anyway (a fault). */
  size_t after_miss = 0;
  size_t after_miss_asked = 0;
  size_t after_miss_not_found = 0;
  /** Repeats after a first lookup that ended otherwise (Timeout, NobodyAnswered, …): nothing kept, so they ask. */
  size_t after_other = 0;
  size_t after_other_asked = 0;
};

struct LookupAsker {
  LabNode node;
  bool shared_network = false;
  bool known = false;
  bool flooder = false;
  /** The stranger that carries the `nested` ones, and those. */
  bool carrier = false;
  bool nested = false;
  std::unique_ptr<CircuitClientCoordinator> circuits;
  /** Helpers whose nested link is being made. */
  std::set<std::string> bridging;
  bool busy = false;
  bool preparing = false;
  int64_t next_ms = 0;
  int64_t started_ms = 0;
  int64_t prepare_until_ms = 0;
  std::string target;
  bool target_has_record = false;
  bool is_repeat = false;
  bool repeat_after_miss = false;
  std::optional<std::string> repeat_target;
  bool repeat_target_missed = false;
  int64_t repeat_at_ms = 0;
  std::set<std::string> looked_up;
  /** The helpers this lookup opened a DHT channel to, in order, and when. */
  std::vector<std::string> asked;
  std::vector<int64_t> asked_ms;
};

int64_t Percentile(std::vector<int64_t> values, const double p) {
  if (values.empty()) {
    return -1;
  }
  std::sort(values.begin(), values.end());
  const size_t i = std::min(values.size() - 1, static_cast<size_t>(p * static_cast<double>(values.size() - 1) + 0.5));
  return values[i];
}

std::string Describe(const char* what, const Outcomes& o) {
  std::ostringstream out;
  out << what << ": n=" << o.lookups << " found=" << o.found << " not_found=" << o.not_found << " timeout=" << o.timeout
      << " nobody=" << o.nobody_answered << " no_helpers=" << o.no_helpers << " rate_limited=" << o.rate_limited
      << " other=" << o.other << " second_helper=" << o.second_helper << " asked_again=" << o.asked_again
      << " limited_everywhere=" << o.limited_everywhere << " ms_p50=" << Percentile(o.ms, 0.5)
      << " ms_p95=" << Percentile(o.ms, 0.95) << " ms_max=" << Percentile(o.ms, 1.0)
      << " again_wait{n=" << o.again_wait_ms.size() << " p50=" << Percentile(o.again_wait_ms, 0.5)
      << " p95=" << Percentile(o.again_wait_ms, 0.95) << " max=" << Percentile(o.again_wait_ms, 1.0) << "}";
  for (const auto& [why, n] : o.others) {
    out << " [" << why << "]=" << n;
  }
  return out.str();
}

/** A PeerId nobody publishes: one derived from random bytes of an ML-DSA public key's size. */
std::string PeerIdWithNoRecord(std::mt19937& rng) {
  crypto::ByteVector bytes(1952);
  for (auto& b : bytes) {
    b = static_cast<uint8_t>(rng());
  }
  return crypto::PeerIdFromMlDsaPublicKey(bytes).valueOr("");
}

/** A scripted helper's answer to one walk ask (§ 8.1's fields). */
std::string ScriptedAnswer(const common::Object& request, const bool unfinished) {
  common::Object answer;
  answer.set("op", "find_peer_result");
  answer.set("req_id", request.getString("req_id").value_or(""));
  answer.set("version", int64_t{kDhtWireVersion});
  answer.set("peer_id", request.getString("peer_id").value_or(""));
  answer.set("records", common::makeArray({}));
  answer.set("closer_peers", DhtCloserPeersToArray({}));
  answer.set("participant", true);
  answer.set("helps", true);
  answer.set("walked", !unfinished);
  if (unfinished) {
    answer.set("unfinished", true);
  }
  return common::DumpJson(answer);
}

/** A host that answers walk asks as `bad` says, on the DHT's channel, and takes part in nothing. */
struct ScriptedHelper {
  LabNetwork* net = nullptr;
  LabNode node;
  BadHelper bad = BadHelper::None;
  struct Held {
    std::shared_ptr<pp::amp::ChannelSession> session;
    std::string answer;
    int64_t due_ms = 0;
  };
  std::vector<std::shared_ptr<Held>> held;
  size_t asks = 0;

  void Serve() {
    pp::amp::AmpRuntime& rt = node.Runtime();
    rt.SetProtocolHandler(
        kDhtProtocolId, [this, &rt](pp::amp::LinkHandle, const std::string& remote_peer_id, const uint32_t channel_id) {
          auto entry = std::make_shared<Held>();
          pp::amp::ChannelPolicy policy = pp::amp::InboundReplyPolicy(
              pp::amp::ControlJsonChannelPolicy(std::chrono::milliseconds(kHelpedAskTimeoutMs)));
          policy.keepalive = pp::amp::KeepaliveTier::Warm;
          std::weak_ptr<Held> weak = entry;
          entry->session =
              rt.BindChannel(remote_peer_id, channel_id, policy, [this, weak](Roe<std::vector<uint8_t>> frame) {
                const auto e = weak.lock();
                if (!frame || !e) {
                  return false;
                }
                const auto request = common::TryParseObject(std::string(frame->begin(), frame->end()));
                if (!request) {
                  return false;
                }
                ++asks;
                const bool unfinished = bad == BadHelper::UnfinishedAtDeadline;
                e->answer = ScriptedAnswer(*request, unfinished);
                e->due_ms = net->clock->NowMs() + (unfinished ? kHelpWalkDeadlineMs : 0);
                return true;
              });
          if (entry->session) {
            held.push_back(entry);
          }
        });
  }

  /** Sends each answer that is due. */
  void Step() {
    const int64_t now = net->clock->NowMs();
    for (auto it = held.begin(); it != held.end();) {
      Held& e = **it;
      if (!e.answer.empty() && now >= e.due_ms) {
        (void)e.session->Send(std::vector<uint8_t>(e.answer.begin(), e.answer.end()));
        it = held.erase(it);
      } else if (!e.session || e.session->IsClosed()) {
        it = held.erase(it);
      } else {
        ++it;
      }
    }
  }
};

std::vector<double> Values(const char* name, const std::vector<double>& defaults);

/**
 * One run; prints its LAB line. LAB_HELPERS_SERVING and LAB_HOSTS_SERVING (0, 1), when set, choose the presets,
 * LAB_DIAL_CAP the helpers' dial cap, and LAB_NETWORK_PER_MINUTE the helpers' network_per_minute (90, the strangers'
 * minute: the in-flight limit alone, the flood case's second one-/24 row).
 */
void RunLookupLab(const LookupLabSetup& given) {
  LookupLabSetup setup = given;
  setup.helpers_serving = Values("LAB_HELPERS_SERVING", {setup.helpers_serving ? 1.0 : 0.0}).front() != 0;
  setup.hosts_serving = Values("LAB_HOSTS_SERVING", {setup.hosts_serving ? 1.0 : 0.0}).front() != 0;
  setup.helper_dial_cap =
      static_cast<size_t>(Values("LAB_DIAL_CAP", {static_cast<double>(setup.helper_dial_cap)}).front());
  setup.network_per_minute =
      static_cast<size_t>(Values("LAB_NETWORK_PER_MINUTE", {static_cast<double>(setup.network_per_minute)}).front());
  constexpr size_t kHosts = 150;
  constexpr size_t kHelpers = 3;
  LabNetwork net;
  net.nodes.resize(kHosts);
  for (size_t i = 0; i < kHosts; ++i) {
    const bool helper = i >= 1 && i <= kHelpers;
    const lab::LabTune tune{.dial_cap = helper ? setup.helper_dial_cap : 0,
                            .max_links = helper ? setup.helper_max_links : 0,
                            .serving = helper ? setup.helpers_serving : setup.hosts_serving};
    ASSERT_TRUE(net.MakeNode(
        net.nodes[i],
        pp::adp::IpEndpoint::V4(10, static_cast<uint8_t>(100 + i / 100), static_cast<uint8_t>(i % 100), 10, 1000),
        tune));
  }
  // Hosts 1..3 help; every asker is a stranger to them (no help_priority), as most askers are in step 1, unless
  // `known` names some: those the helpers know.
  auto known_ids = std::make_shared<std::set<std::string>>();
  const auto start = [&net, &setup, known_ids](LabNode& node, const LabNode* seed, const bool help) {
    AmpDhtProtocolConfig cfg = LabNetwork::BaseConfig(node, seed);
    cfg.participate = true;
    cfg.help = help;
    if (setup.network_per_minute > 0) {
      cfg.help_limits.network_per_minute = setup.network_per_minute;
    }
    if (help && setup.known > 0) {
      cfg.help_priority = [known_ids](const std::string& asker) {
        return known_ids->count(asker) ? DhtHelpPriority::Known : DhtHelpPriority::Stranger;
      };
    }
    net.StartDht(node, cfg);
  };
  start(net.nodes[0], nullptr, false);
  for (size_t i = 1; i < kHosts; ++i) {
    start(net.nodes[i], &net.nodes[0], i <= kHelpers);
    net.PumpUntil([] { return false; }, 40); // started one by one, as hosts join
  }
  net.PumpUntil([&] { return net.nodes[1].dht->RoutingTable().Size() >= 40; }, 6000);
  for (size_t i = 0; i < 2000; ++i) { // publishes and refreshes settle
    net.Pump();
  }

  std::mt19937 rng(setup.seed);
  std::vector<size_t> others;
  for (size_t i = kHelpers + 1; i < kHosts; ++i) {
    others.push_back(i);
  }
  others.push_back(0);
  std::shuffle(others.begin(), others.end(), rng);
  const size_t gone = static_cast<size_t>(setup.gone * static_cast<double>(others.size()));
  for (size_t i = 0; i < gone; ++i) {
    net.nodes[others[i]].gone = true;
  }
  std::vector<std::string> live;
  for (size_t i = gone; i < others.size(); ++i) {
    live.push_back(net.nodes[others[i]].peer_id);
  }
  // The helpers start cold: links from building the table go, so their walks dial.
  for (size_t i = 0; i < 1500; ++i) {
    net.Pump();
  }

  // The third helper: a sound host, gone, or a scripted one in its place.
  std::vector<std::pair<std::string, std::string>> helpers; // PeerId, multiaddr
  for (size_t h = 1; h <= kHelpers; ++h) {
    helpers.emplace_back(net.nodes[h].peer_id, net.nodes[h].ma);
  }
  ScriptedHelper scripted;
  if (setup.bad == BadHelper::Gone) {
    net.nodes[kHelpers].gone = true;
  } else if (setup.bad != BadHelper::None) {
    scripted.net = &net;
    scripted.bad = setup.bad;
    ASSERT_TRUE(net.MakeNode(scripted.node, pp::adp::IpEndpoint::V4(10, 90, 0, 1, 1000)));
    scripted.Serve();
    net.others.push_back(&scripted.node);
    helpers.back() = {scripted.node.peer_id, scripted.node.ma};
  }

  const size_t direct_askers = setup.askers + setup.flooders + (setup.nested > 0 ? 1 : 0);
  std::vector<LookupAsker> askers(direct_askers + setup.nested);
  for (size_t a = 0; a < askers.size(); ++a) {
    LookupAsker& asker = askers[a];
    asker.carrier = setup.nested > 0 && a == setup.askers + setup.flooders;
    asker.nested = a >= direct_askers;
    if (asker.carrier || asker.nested) {
      asker.flooder = asker.nested && setup.nested_flood;
      const size_t n = a - (setup.askers + setup.flooders);
      const pp::adp::IpEndpoint at = asker.carrier ? pp::adp::IpEndpoint::V4(10, 50, 0, 1, 1000)
                                                   : pp::adp::IpEndpoint::V4(10, static_cast<uint8_t>(60 + n / 250),
                                                                             static_cast<uint8_t>(n % 250), 1, 1000);
      ASSERT_TRUE(net.MakeNode(asker.node, at));
      AmpDhtProtocolConfig cfg = LabNetwork::BaseConfig(asker.node, nullptr);
      cfg.participate = false;
      cfg.lookup = DhtLookupMode::Helped;
      cfg.helper_order = setup.order;
      cfg.helper_order_secret.resize(32);
      for (auto& b : cfg.helper_order_secret) {
        b = static_cast<uint8_t>(rng());
      }
      for (size_t h = 0; h < helpers.size(); ++h) {
        const auto& [peer_id, ma] = helpers[h];
        // A nested asker's direct dials to a helper go unanswered (an address where nothing is, as a network that
        // lets nothing through): its asks go on the link nested over its carrier, as Amp's rule picks it.
        const std::string at = asker.carrier
                                   ? ma
                                   : pp::amp::FormatAdpMultiaddr(
                                         pp::adp::IpEndpoint::V4(10, 99, 0, static_cast<uint8_t>(1 + h), 1000), peer_id)
                                         .valueOr("");
        ASSERT_TRUE(static_cast<bool>(asker.node.Runtime().RegisterEndpoint(peer_id, at)));
        cfg.helpers.push_back(peer_id);
      }
      if (asker.nested) {
        ASSERT_TRUE(static_cast<bool>(asker.node.Runtime().RegisterEndpoint("carrier", askers[a - n].node.ma)));
        asker.node.Runtime().EnableNestedCarrierAccept(true);
        asker.circuits = std::make_unique<CircuitClientCoordinator>(asker.node.Runtime());
        asker.circuits->Start();
      }
      net.StartDht(asker.node, cfg);
      const int64_t every = asker.flooder ? setup.flood_every_ms : setup.every_ms;
      asker.next_ms = net.clock->NowMs() + static_cast<int64_t>(rng() % static_cast<uint32_t>(every));
      continue;
    }
    asker.flooder = a >= setup.askers;
    asker.known = !asker.flooder && a < setup.known;
    asker.shared_network = !asker.flooder && a < setup.one_network;
    const size_t f = a - setup.askers; // a flooder's index
    const pp::adp::IpEndpoint addr =
        asker.flooder ? (setup.flood_one_network ? pp::adp::IpEndpoint::V4(10, 31, 0, static_cast<uint8_t>(1 + f), 1000)
                                                 : pp::adp::IpEndpoint::V4(10, static_cast<uint8_t>(40 + f / 250),
                                                                           static_cast<uint8_t>(f % 250), 1, 1000))
        : asker.shared_network
            ? pp::adp::IpEndpoint::V4(10, 30, 0, static_cast<uint8_t>(1 + a), 1000)
            : pp::adp::IpEndpoint::V4(10, static_cast<uint8_t>(20 + a / 250), static_cast<uint8_t>(a % 250), 1, 1000);
    ASSERT_TRUE(net.MakeNode(asker.node, addr));
    if (asker.known) {
      known_ids->insert(asker.node.peer_id);
    }
    AmpDhtProtocolConfig cfg = LabNetwork::BaseConfig(asker.node, nullptr);
    cfg.participate = false;
    cfg.lookup = DhtLookupMode::Helped;
    cfg.helper_order = setup.order;
    cfg.helper_order_secret.resize(32);
    for (auto& b : cfg.helper_order_secret) {
      b = static_cast<uint8_t>(rng());
    }
    for (const auto& [peer_id, ma] : helpers) {
      ASSERT_TRUE(static_cast<bool>(asker.node.Runtime().RegisterEndpoint(peer_id, ma)));
      cfg.helpers.push_back(peer_id);
    }
    net.StartDht(asker.node, cfg);
    const int64_t every = asker.flooder ? setup.flood_every_ms : setup.every_ms;
    asker.next_ms = net.clock->NowMs() + static_cast<int64_t>(rng() % static_cast<uint32_t>(every));
  }
  for (LookupAsker& asker : askers) {
    net.others.push_back(&asker.node);
    asker.node.Runtime().AddChannelOpenListener([&asker, &net](const pp::amp::ChannelOpenEvent& event) {
      if (asker.busy && event.outbound && event.protocol_id == kDhtProtocolId) {
        asker.asked.push_back(event.peer_id);
        asker.asked_ms.push_back(net.clock->NowMs());
      }
    });
  }

  // The carrier relays its nested askers' circuits to the helpers, over its own links to them.
  std::unique_ptr<CircuitRelayServer> relay;
  if (setup.nested > 0) {
    relay = std::make_unique<CircuitRelayServer>(askers[setup.askers + setup.flooders].node.Runtime());
    relay->Start();
    relay->SetServeInbound(true);
    for (size_t h = 1; h <= kHelpers; ++h) {
      net.nodes[h].Runtime().EnableNestedCarrierAccept(true);
    }
  }
  // A nested asker's link to a helper: a circuit through its carrier, and a link nested over it.
  size_t bridges = 0;
  size_t bridges_failed = 0;
  // Each 500 ms sample of a nested asker's links at a helper: counted under its carrier's network, or elsewhere.
  struct {
    size_t under_carrier = 0, elsewhere = 0;
  } nested_seen;
  const std::string carrier_network =
      setup.nested > 0 ? NetworkOfAddress(askers[setup.askers + setup.flooders].node.ma) : std::string();
  const auto bridge = [&bridges, &bridges_failed](LookupAsker& asker, const std::string& helper_id,
                                                  const std::string& helper_ma) {
    if (!asker.bridging.insert(helper_id).second) {
      return;
    }
    ++bridges;
    asker.node.Runtime().EnsureAssociation("carrier", [](pp::amp::LinkRoe) {});
    CircuitBridgeTarget target;
    // Named by address: the carrier's minute of new targets (16 a dialer) runs on the real clock, which the lab's
    // virtual minutes outrun, so it refuses more here than in real time (only the nested flood meets it).
    target.target_peer_id = helper_id;
    target.target_multiaddr = helper_ma;
    target.target_protocol = pp::amp::kAmpCircuitCarrierProtocolId;
    LookupAsker* who = &asker;
    (void)asker.circuits->StartBridge(
        "carrier", target, {}, {}, [who, helper_id, &bridges_failed](CircuitClientCoordinator::BridgeRoe done) {
          if (!done || !done->session) {
            if (std::getenv("LAB_DEBUG")) {
              std::fprintf(stderr, "LAB bridge refused: %s\n", done ? "no session" : done.error().message.c_str());
            }
            ++bridges_failed;
            who->bridging.erase(helper_id);
            return;
          }
          who->node.Runtime().EstablishNestedOverCarrier(helper_id, done->session, true,
                                                         [who, helper_id, &bridges_failed](pp::amp::LinkRoe nested) {
                                                           bridges_failed += nested ? 0 : 1;
                                                           who->bridging.erase(helper_id);
                                                         });
        });
  };

  std::vector<DhtOpsStats> before;
  std::vector<pp::amp::PeerLinkCapStats> caps_before;
  struct Yielded {
    uint64_t seen = 0;
    uint64_t dial_cap = 0;
    uint64_t table = 0;
    size_t peak_links = 0;
  };
  std::vector<Yielded> yielded(kHelpers);
  const size_t kMaxLinks = setup.helper_max_links > 0 ? setup.helper_max_links
                           : setup.helpers_serving    ? MakeMeshLinkConfig(MeshRole::ServingNode).max_links
                                                      : MakeMeshLinkConfig(MeshRole::Desktop).max_links;
  // What fills a helper's table, by kind, sampled each 500 ms: the peak sample and the sum for the mean.
  struct Fill {
    size_t total = 0, askers = 0, flooders = 0, walk_links = 0, host_links = 0, rest = 0;
  };
  struct Fills {
    Fill peak;
    Fill sum;
    size_t samples = 0;
  };
  std::vector<Fills> fills(kHelpers);
  std::vector<std::map<std::string, int64_t>> last_ask_ms(kHelpers);
  for (size_t h = 1; h <= kHelpers; ++h) {
    net.nodes[h].Runtime().AddChannelOpenListener([&last_ask_ms, &net, h](const pp::amp::ChannelOpenEvent& event) {
      if (event.outbound && event.protocol_id == kDhtProtocolId) {
        last_ask_ms[h - 1][event.peer_id] = net.clock->NowMs();
      }
    });
  }
  int64_t next_sample_ms = 0;
  int64_t next_drop_ms = 0;
  for (size_t h = 1; h <= kHelpers; ++h) {
    before.push_back(net.nodes[h].dht->Stats());
    caps_before.push_back(net.nodes[h].Runtime().CapStats());
    yielded[h - 1].seen = caps_before.back().yielding_dials_refused;
  }
  Outcomes with_record;
  Outcomes no_record;
  Outcomes shared_net;
  Outcomes own_net;
  Outcomes known_record;
  Outcomes stranger_record;
  Outcomes flood;
  Outcomes carrier_out;
  Outcomes nested_out;
  const bool mixed = setup.known > 0 || setup.flooders > 0 || setup.nested > 0;
  Repeats repeats;

  const auto finish = [&](LookupAsker& asker, const AmpDhtProtocol::FindPeerRoe& result) {
    if (!asker.busy) {
      return;
    }
    asker.busy = false;
    const int64_t took = net.clock->NowMs() - asker.started_ms;
    const bool asked = !asker.asked.empty();
    const bool found = result && result->record.peer_id == asker.target;
    const auto code = result ? DhtClient::Err::Ok : result.error().GetCode();
    const bool limited = !result && code == DhtClient::Err::ProtocolError &&
                         result.error().message.find("rate_limited") != std::string::npos;
    if (asker.is_repeat) {
      if (asker.repeat_after_miss) {
        ++repeats.after_miss;
        repeats.after_miss_asked += asked ? 1 : 0;
        repeats.after_miss_not_found += code == DhtClient::Err::NotFound ? 1 : 0;
      } else {
        ++repeats.after_other;
        repeats.after_other_asked += asked ? 1 : 0;
      }
      return;
    }
    Outcomes* by_kind = !mixed                     ? nullptr
                        : asker.nested             ? &nested_out
                        : asker.carrier            ? &carrier_out
                        : asker.flooder            ? &flood
                        : !asker.target_has_record ? nullptr
                        : asker.known              ? &known_record
                                                   : &stranger_record;
    for (Outcomes* o : {asker.flooder || asker.nested || asker.carrier ? nullptr
                        : asker.target_has_record                      ? &with_record
                                                                       : &no_record,
                        setup.one_network > 0 ? (asker.shared_network ? &shared_net : &own_net) : nullptr, by_kind}) {
      if (!o) {
        continue;
      }
      ++o->lookups;
      if (found) {
        ++o->found;
      } else if (code == DhtClient::Err::NotFound) {
        ++o->not_found;
      } else if (code == DhtClient::Err::Timeout) {
        ++o->timeout;
      } else if (code == DhtClient::Err::NobodyAnswered) {
        ++o->nobody_answered;
      } else if (code == DhtClient::Err::NoHelpers) {
        ++o->no_helpers;
      } else if (limited) {
        ++o->rate_limited;
      } else {
        ++o->other;
        ++o->others[std::to_string(static_cast<int>(code)) + ":" + result.error().message];
      }
      std::set<std::string> distinct(asker.asked.begin(), asker.asked.end());
      o->second_helper += distinct.size() > 1 ? 1 : 0;
      o->asked_again += distinct.size() < asker.asked.size() ? 1 : 0;
      for (size_t j = 1; j < asker.asked.size(); ++j) {
        if (asker.asked[j] == asker.asked[j - 1]) {
          const int64_t until = j + 1 < asker.asked_ms.size() ? asker.asked_ms[j + 1] : net.clock->NowMs();
          o->again_wait_ms.push_back(until - asker.asked_ms[j]);
        }
      }
      o->limited_everywhere += (limited || code == DhtClient::Err::NoHelpers) ? 1 : 0;
      o->ms.push_back(took);
    }
    if (!asker.target_has_record && !asker.flooder) { // its repeat, within the minute a miss is kept
      asker.repeat_target = asker.target;
      asker.repeat_target_missed = code == DhtClient::Err::NotFound;
      asker.repeat_at_ms = net.clock->NowMs() + 20'000;
    }
  };

  const auto begin_lookup = [&](LookupAsker& asker) {
    asker.preparing = false;
    asker.busy = true;
    asker.asked.clear();
    asker.asked_ms.clear();
    asker.started_ms = net.clock->NowMs();
    asker.node.dht->FindPeer(asker.target,
                             [&finish, &asker](AmpDhtProtocol::FindPeerRoe result) { finish(asker, result); });
  };

  const int64_t start_ms = net.clock->NowMs();
  const int64_t end_ms = start_ms + setup.run_ms;
  while (net.clock->NowMs() < end_ms) {
    const int64_t now = net.clock->NowMs();
    for (LookupAsker& asker : askers) {
      if (asker.busy) {
        continue;
      }
      if (asker.preparing) {
        bool ready = true;
        for (const auto& [peer_id, ma] : helpers) {
          const bool up = asker.node.Runtime().ConnectedLinkFor(peer_id).has_value();
          ready = ready && (setup.cold && !asker.nested ? !up : up);
        }
        if (ready || now >= asker.prepare_until_ms) {
          begin_lookup(asker);
        }
        continue;
      }
      if (asker.repeat_target && now >= asker.repeat_at_ms) {
        asker.target = *asker.repeat_target;
        asker.target_has_record = false;
        asker.is_repeat = true;
        asker.repeat_after_miss = asker.repeat_target_missed;
        asker.repeat_target.reset();
      } else if (now >= asker.next_ms) {
        asker.next_ms = now + (asker.flooder ? setup.flood_every_ms : setup.every_ms);
        asker.is_repeat = false;
        const bool with = !asker.flooder && std::uniform_real_distribution<double>(0, 1)(rng) >= setup.no_record;
        asker.target_has_record = with;
        if (with) {
          std::vector<std::string> fresh;
          for (const std::string& id : live) {
            if (!asker.looked_up.count(id)) {
              fresh.push_back(id);
            }
          }
          if (fresh.empty()) {
            continue;
          }
          asker.target = fresh[rng() % fresh.size()];
        } else {
          asker.target = PeerIdWithNoRecord(rng);
        }
        asker.looked_up.insert(asker.target);
      } else {
        continue;
      }
      // A repeat keeps the links as they are; a first lookup finds them as `cold` says.
      asker.preparing = true;
      asker.prepare_until_ms = now + 5'000;
      for (const auto& [peer_id, ma] : helpers) {
        if (asker.is_repeat) {
          continue;
        }
        if (asker.nested) { // its links stay up: made again when one went
          if (!asker.node.Runtime().ConnectedLinkFor(peer_id).has_value()) {
            bridge(asker, peer_id, ma);
          }
          continue;
        }
        if (setup.cold) {
          (void)asker.node.Runtime().RequestDropLink(peer_id);
        } else {
          asker.node.Runtime().EnsureAssociation(peer_id, [](pp::amp::LinkRoe) {});
        }
      }
      if (asker.is_repeat) {
        begin_lookup(asker);
      }
    }
    if (scripted.net) {
      scripted.Step();
    }
    net.Pump();
    // Yielding dials refused, by what bound: the link table (its headroom gone) or else the dial cap's headroom.
    for (size_t h = 1; h <= kHelpers; ++h) {
      pp::amp::AmpRuntime& rt = net.nodes[h].Runtime();
      const uint64_t refused = rt.CapStats().yielding_dials_refused;
      const uint64_t fresh = refused - yielded[h - 1].seen;
      yielded[h - 1].seen = refused;
      const bool table_bound = rt.CountLinks() + pp::amp::kYieldingLinkHeadroom >= kMaxLinks;
      (table_bound ? yielded[h - 1].table : yielded[h - 1].dial_cap) += fresh;
      yielded[h - 1].peak_links = std::max(yielded[h - 1].peak_links, rt.CountLinks());
    }
    const int64_t now_ms = net.clock->NowMs();
    if (now_ms >= next_sample_ms) {
      next_sample_ms = now_ms + 500;
      for (size_t h = 1; h <= kHelpers; ++h) {
        pp::amp::AmpRuntime& rt = net.nodes[h].Runtime();
        Fill fill;
        fill.total = rt.CountLinks();
        for (LookupAsker& asker : askers) {
          const std::vector<pp::amp::LinkSnapshotEx> links = rt.LinksOfPeer(asker.node.peer_id);
          if (!links.empty()) {
            ++(asker.flooder ? fill.flooders : fill.askers);
          }
          if (asker.nested) { // the network the helper counts it under: its carrier's
            for (const pp::amp::LinkSnapshotEx& link : links) {
              ++(NetworkOfLink(link) == carrier_network ? nested_seen.under_carrier : nested_seen.elsewhere);
            }
          }
        }
        for (size_t i = 0; i < net.nodes.size(); ++i) {
          if (i == h) {
            continue;
          }
          const std::vector<pp::amp::LinkSnapshotEx> links = rt.LinksOfPeer(net.nodes[i].peer_id);
          if (!links.empty()) {
            ++(links.front().yielding ? fill.walk_links : fill.host_links);
          }
        }
        const size_t counted = fill.askers + fill.flooders + fill.walk_links + fill.host_links;
        fill.rest = fill.total > counted ? fill.total - counted : 0;
        Fills& f = fills[h - 1];
        if (fill.total >= f.peak.total) {
          f.peak = fill;
        }
        f.sum.total += fill.total;
        f.sum.askers += fill.askers;
        f.sum.flooders += fill.flooders;
        f.sum.walk_links += fill.walk_links;
        f.sum.host_links += fill.host_links;
        f.sum.rest += fill.rest;
        ++f.samples;
      }
    }
    if (setup.drop_walk_links && now_ms >= next_drop_ms) {
      next_drop_ms = now_ms + 100;
      for (size_t h = 1; h <= kHelpers; ++h) {
        pp::amp::AmpRuntime& rt = net.nodes[h].Runtime();
        for (size_t i = 0; i < net.nodes.size(); ++i) {
          if (i == h) {
            continue;
          }
          const std::string& peer = net.nodes[i].peer_id;
          const auto asked = last_ask_ms[h - 1].find(peer);
          if (asked == last_ask_ms[h - 1].end() || now_ms - asked->second < 1000) {
            continue;
          }
          const std::vector<pp::amp::LinkSnapshotEx> links = rt.LinksOfPeer(peer);
          if (!links.empty() && links.front().yielding) {
            (void)rt.RequestDropLink(peer);
          }
        }
      }
    }
  }
  // Lookups in flight at the end are let go: not counted.

  std::ostringstream helper_line;
  for (size_t h = 1; h <= kHelpers; ++h) {
    const DhtOpsStats s = net.nodes[h].dht->Stats();
    const DhtOpsStats& b = before[h - 1];
    const double minutes = static_cast<double>(setup.run_ms) / 60'000.0;
    helper_line << " h" << h << "{walks/min="
                << static_cast<double>((s.help_walks_strangers - b.help_walks_strangers) +
                                       (s.help_walks_known - b.help_walks_known)) /
                       minutes
                << " held/min=" << static_cast<double>(s.help_answered_held - b.help_answered_held) / minutes
                << " refused{helper=" << s.help_refused_helper - b.help_refused_helper
                << " strangers=" << s.help_refused_strangers - b.help_refused_strangers
                << " network=" << s.help_refused_network - b.help_refused_network
                << " asker=" << s.help_refused_asker - b.help_refused_asker
                << "} deadline=" << s.help_deadline_answers - b.help_deadline_answers
                << " asks_refused_here=" << s.help_asks_refused_here - b.help_asks_refused_here << "/"
                << s.help_asks - b.help_asks;
    const pp::amp::PeerLinkCapStats caps = net.nodes[h].Runtime().CapStats();
    const pp::amp::PeerLinkCapStats& cb = caps_before[h - 1];
    helper_line << " by{paced=" << s.help_dials_paced - b.help_dials_paced
                << " yielded_dial_cap=" << yielded[h - 1].dial_cap << " yielded_table=" << yielded[h - 1].table
                << " own_at_cap=" << caps.dials_refused_at_cap - cb.dials_refused_at_cap
                << " own_table_full=" << caps.dials_refused_table_full - cb.dials_refused_table_full
                << " peak_links=" << yielded[h - 1].peak_links << "}";
    const Fills& f = fills[h - 1];
    const auto mean = [&f](const size_t sum) {
      return f.samples ? static_cast<double>(sum) / static_cast<double>(f.samples) : 0.0;
    };
    helper_line << " fill{peak=" << f.peak.total << "(askers=" << f.peak.askers << " flooders=" << f.peak.flooders
                << " walk_links=" << f.peak.walk_links << " host_links=" << f.peak.host_links << " rest=" << f.peak.rest
                << ") mean=" << mean(f.sum.total) << "(askers=" << mean(f.sum.askers)
                << " flooders=" << mean(f.sum.flooders) << " walk_links=" << mean(f.sum.walk_links)
                << " host_links=" << mean(f.sum.host_links) << " rest=" << mean(f.sum.rest) << ")}}";
  }
  if (scripted.net) {
    helper_line << " scripted{asks=" << scripted.asks << "}";
  }
  const size_t cfg_network_per_minute =
      setup.network_per_minute > 0 ? setup.network_per_minute : DhtHelpLimits{}.network_per_minute;
  std::printf(
      "LAB seed=%u gone=%.0f%% order=%s no_record=%.0f%% %s bad=%s askers=%zu every=%llds one_network=%zu "
      "helpers=%s hosts=%s helper_max_links=%zu helper_dial_cap=%zu network_per_minute=%zu | "
      "%s | %s | repeats{after_miss=%zu asked=%zu not_found=%zu after_other=%zu asked=%zu} |%s",
      setup.seed, setup.gone * 100, setup.order == DhtHelperOrder::InTurn ? "InTurn" : "ByTarget",
      setup.no_record * 100, setup.cold ? "cold" : "warm", BadHelperName(setup.bad), setup.askers,
      static_cast<long long>(setup.every_ms / 1000), setup.one_network, setup.helpers_serving ? "serving" : "desktop",
      setup.hosts_serving ? "serving" : "desktop", kMaxLinks, setup.helper_dial_cap, cfg_network_per_minute,
      Describe("record", with_record).c_str(), Describe("no_record", no_record).c_str(), repeats.after_miss,
      repeats.after_miss_asked, repeats.after_miss_not_found, repeats.after_other, repeats.after_other_asked,
      helper_line.str().c_str());
  if (setup.one_network > 0) {
    std::printf(" | %s | %s", Describe("shared_net", shared_net).c_str(), Describe("own_net", own_net).c_str());
  }
  if (mixed) {
    std::printf(
        " | known=%zu flooders=%zu flood_every=%llds flood_one_network=%d max_links=%zu drop_walk_links=%d | %s"
        " | %s | %s",
        setup.known, setup.flooders, static_cast<long long>(setup.flood_every_ms / 1000),
        setup.flood_one_network ? 1 : 0, kMaxLinks, setup.drop_walk_links ? 1 : 0,
        Describe("known", known_record).c_str(), Describe("strangers", stranger_record).c_str(),
        Describe("flood", flood).c_str());
  }
  if (setup.nested > 0) {
    std::printf(" | nested=%zu nested_flood=%d bridges=%zu failed=%zu seen{under_carrier=%zu elsewhere=%zu} | %s | %s",
                setup.nested, setup.nested_flood ? 1 : 0, bridges, bridges_failed, nested_seen.under_carrier,
                nested_seen.elsewhere, Describe("carrier", carrier_out).c_str(),
                Describe("nested", nested_out).c_str());
  }
  std::printf("\n");
  std::fflush(stdout);
  for (LookupAsker& asker : askers) {
    if (asker.circuits) {
      asker.circuits->Stop();
    }
  }
  if (relay) {
    relay->Stop();
  }
  net.Stop();
}

/** The comma-separated numbers in the environment variable `name`, or `defaults` when it is unset. */
std::vector<double> Values(const char* name, const std::vector<double>& defaults) {
  const char* env = std::getenv(name);
  if (!env) {
    return defaults;
  }
  std::vector<double> values;
  std::stringstream in(env);
  std::string item;
  while (std::getline(in, item, ',')) {
    values.push_back(std::stod(item));
  }
  return values;
}

// L1: helper-only hosts, warm and cold, under each order, at none / a quarter / half gone, with 5 % and 25 % of the
// first lookups toward PeerIds with no record (§ 8.8's honest mix). 40 askers, one lookup each a minute.
TEST(DhtHelpedLookupLab, DISABLED_HostsThatLookUpOnlyThroughHelpers) {
  ASSERT_GE(sodium_init(), 0);
  // LAB_SEEDS, LAB_NO_RECORD, LAB_ORDER (0 InTurn, 1 ByTarget), LAB_COLD (0, 1), LAB_GONE narrow the loops; LAB_ASKERS
  // and LAB_EVERY_S set the load.
  for (const double seed : Values("LAB_SEEDS", {1, 2, 3, 4, 5})) {
    for (const double no_record : Values("LAB_NO_RECORD", {0.05, 0.25})) {
      for (const double order : Values("LAB_ORDER", {0, 1})) {
        for (const double cold : Values("LAB_COLD", {0, 1})) {
          for (const double gone : Values("LAB_GONE", {0.0, 0.25, 0.5})) {
            RunLookupLab({.gone = gone,
                          .order = order == 0 ? DhtHelperOrder::InTurn : DhtHelperOrder::ByTarget,
                          .no_record = no_record,
                          .cold = cold != 0,
                          .askers = static_cast<size_t>(Values("LAB_ASKERS", {40}).front()),
                          .every_ms = static_cast<int64_t>(Values("LAB_EVERY_S", {60}).front() * 1000),
                          .seed = static_cast<uint32_t>(seed)});
          }
        }
      }
    }
  }
}

// The worst helper (§ 8.8): the third of the three gone (its dial unanswered), answering each walk ask only at the
// walk's deadline (`unfinished`), or answering at once with no record and `walked: true`; toward records that exist,
// warm, under each order. LAB_BAD (1 gone, 2 unfinished, 3 false NotFound), LAB_ORDER, LAB_GONE narrow the loops.
TEST(DhtHelpedLookupLab, DISABLED_OneOfTheHelpersIsBad) {
  ASSERT_GE(sodium_init(), 0);
  for (const double seed : Values("LAB_SEEDS", {1, 2, 3, 4, 5})) {
    for (const double bad : Values("LAB_BAD", {1, 2, 3})) {
      for (const double order : Values("LAB_ORDER", {0, 1})) {
        for (const double gone : Values("LAB_GONE", {0.0})) {
          RunLookupLab({.gone = gone,
                        .order = order == 0 ? DhtHelperOrder::InTurn : DhtHelperOrder::ByTarget,
                        .bad = static_cast<BadHelper>(static_cast<int>(bad)),
                        .seed = static_cast<uint32_t>(seed)});
        }
      }
    }
  }
}

// The flood (§ 8.8): 40 askers the helpers know and 10 honest strangers, each looking up a record once a minute,
// beside strangers that look up only PeerIds with no record at the per-asker limit (one each 10 s), from many networks
// or all from one. LAB_SEEDS, LAB_FLOODERS, LAB_FLOOD_ONE_NETWORK (0, 1) narrow the loops; LAB_MAX_LINKS (the helpers'
// table, 0 Amp's) and LAB_DROP_WALK_LINKS (0, 1) set the levers.
TEST(DhtHelpedLookupLab, DISABLED_AFloodOfLookupsWithNoRecord) {
  ASSERT_GE(sodium_init(), 0);
  for (const double seed : Values("LAB_SEEDS", {1, 2, 3, 4, 5})) {
    for (const double flooders : Values("LAB_FLOODERS", {0, 10, 20, 40, 80})) {
      for (const double one_network : Values("LAB_FLOOD_ONE_NETWORK", {0, 1})) {
        for (const double max_links : Values("LAB_MAX_LINKS", {0})) {
          for (const double drop : Values("LAB_DROP_WALK_LINKS", {0})) {
            RunLookupLab({.askers = 50,
                          .every_ms = 60'000,
                          .seed = static_cast<uint32_t>(seed),
                          .known = 40,
                          .flooders = static_cast<size_t>(flooders),
                          .flood_one_network = one_network != 0,
                          .helper_max_links = static_cast<size_t>(max_links),
                          .drop_walk_links = drop != 0});
          }
        }
      }
    }
  }
}

// L3 (§ 8.8): one stranger that asks directly and relays others, whose links to the helpers are nested over carriers on
// its own: they and it are one network at a helper, whatever their PeerIds. Beside the flood case's 40 known askers and
// 10 honest strangers; the nested ones look up records once a minute as they do, or only PeerIds with no record at the
// per-asker limit. LAB_SEEDS, LAB_NESTED, LAB_NESTED_FLOOD (0, 1) narrow the loops.
TEST(DhtHelpedLookupLab, DISABLED_AskersBehindOneCarrier) {
  ASSERT_GE(sodium_init(), 0);
  for (const double seed : Values("LAB_SEEDS", {1, 2, 3, 4, 5})) {
    for (const double nested : Values("LAB_NESTED", {0, 10, 20, 40, 80})) {
      for (const double flood : Values("LAB_NESTED_FLOOD", {0, 1})) {
        RunLookupLab({.askers = 50,
                      .every_ms = 60'000,
                      .seed = static_cast<uint32_t>(seed),
                      .known = 40,
                      .nested = static_cast<size_t>(nested),
                      .nested_flood = flood != 0});
      }
    }
  }
}

} // namespace
} // namespace pp::mesh
