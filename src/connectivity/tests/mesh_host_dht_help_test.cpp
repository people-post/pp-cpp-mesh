// A whole host walking for an asker (docs/DHT.md § 8.2, § 8.8): its helped walks' dials and links are yielding work,
// nothing the host runs on a new link claims them, and its own lookup at full help load is never refused for them.
#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "amp/link/PeerId.h"
#include "common/ValueJson.h"
#include "common/metrics/MetricsRegistry.h"
#include "crypto/MlDsa.h"
#include "crypto/PeerId.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/dht/DhtRecordCodec.h"
#include "mesh/dht/DhtTypes.h"
#include "mesh/host/MeshHost.h"
#include "mesh/host/MeshHostInternal.h"
#include "mesh/reach/PeerReachRecord.h"
#include "mesh/reach/PeerReachSelect.h"
#include "mesh/testing/mesh_harness_support.h"
#include "mesh/testing/raw_json_exchange.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <sodium.h>

#include <ctime>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

const std::string kNobody = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";
const std::string kNobodyElse = "QmXoypizjW3WknFiJnKLwHCnL72vedxjQkDDP1mXWo6uco";

struct Node {
  std::unique_ptr<MetricsRegistry> metrics = std::make_unique<MetricsRegistry>();
  std::unique_ptr<MeshHost> host = std::make_unique<MeshHost>(MeshExecutors{}, *metrics);
  std::string peer_id;
  std::string ma;
  pp::amp::MshIdentity identity;
  std::shared_ptr<pp::adp::MemoryDatagramIo> io;
  pp::amp::AmpRuntime& Runtime() { return MeshHostInternal::Amp(*host)->Runtime(); }
};

/** H helps; R, in H's query peers, answers every walk ask by naming `named`; X asks H to walk. */
struct HelpingHost {
  std::shared_ptr<pp::adp::VirtualClock> clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub = pp::adp::MemoryDatagramIo::MakeHub();
  Node h;
  Node r;
  Node x;
  std::vector<DhtCloserPeer> named;
  /** What R names for a target given here, in place of `named`. */
  std::map<std::string, std::vector<DhtCloserPeer>> named_for;
  /** M: a DHT server H has never met, which answers every find_peer (`m_asks`); attached when `with_m`. */
  bool with_m = false;
  Node m;
  size_t m_asks = 0;
  /** Set: H's DHT takes its liveness from this record instead (WireDhtReach). */
  PeerReachRecord* marks = nullptr;
  /** Off while H starts (its own lookups there would name them too, and fill its dials). */
  bool r_names = false;
  size_t r_asked = 0;
  /** R answers a lookup of itself with its own signed record (so H admits it to its table). */
  bool r_serves_own_record = false;
  /** H's DHT takes its liveness from its reach record, as a consumer wires it (WireDhtReach). */
  bool wire_reach_held_down = false;
  /** H's yielding dials wait out the whole dial_timeout too (Amp gives a silent address up at 800 ms otherwise). */
  bool h_waits_out_dials = false;
  std::vector<std::shared_ptr<pp::amp::ChannelSession>> r_sessions;
  std::optional<MeshConnectivity> connectivity;

  bool Attach(Node& node, const uint8_t last_octet, const std::function<void(pp::amp::PeerLinkConfig&)>& tune = {}) {
    const auto addr = pp::adp::IpEndpoint::V4(10, 0, 0, last_octet, 1000);
    auto keys = crypto::MlDsa::GenerateKeyPair();
    if (!keys) {
      return false;
    }
    node.identity.ml_dsa_secret_key = std::move(keys->secret_key);
    node.identity.ml_dsa_public_key = std::move(keys->public_key);
    auto peer_id = crypto::PeerIdFromMlDsaPublicKey(node.identity.ml_dsa_public_key);
    node.io = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr);
    auto stack = peer_id ? test::MakeHarnessStack(node.io, clock, node.identity, *peer_id, tune)
                         : pp::Roe<std::unique_ptr<pp::amp::AmpStack>>(pp::Error("no peer id"));
    auto ma = peer_id ? pp::amp::FormatAdpMultiaddr(addr, *peer_id) : pp::Roe<std::string>(pp::Error("no peer id"));
    if (!stack || !ma) {
      return false;
    }
    node.peer_id = *peer_id;
    node.ma = *ma;
    (*stack)->Runtime().SetAcceptInbound(true);
    return static_cast<bool>(MeshHostInternal::AttachAmpStack(*node.host, std::move(*stack), node.ma));
  }

  bool Make() {
    // H's dial cap leaves a yielding dial room for one in flight (cap − headroom − 1): a walk's three asks at once
    // meet it, so its own lookup beside runs at a full help load.
    const auto small_cap = [this](pp::amp::PeerLinkConfig& c) {
      c.max_concurrent_dials = pp::amp::kYieldingDialHeadroom + 2;
      if (h_waits_out_dials) {
        c.dial_attempt_timeout = c.dial_timeout;
      }
    };
    if (!Attach(h, 1, small_cap) || !Attach(r, 2) || !Attach(x, 3) || (with_m && !Attach(m, 4))) {
      return false;
    }
    if (with_m) {
      m.Runtime().SetProtocolHandler(kDhtProtocolId, [this](pp::amp::LinkHandle, const std::string& remote,
                                                            const uint32_t channel_id) {
        auto holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
        *holder = m.Runtime().BindChannel(
            remote, channel_id, pp::amp::ControlJsonChannelPolicy(), [this, holder](Roe<std::vector<uint8_t>> frame) {
              if (!frame || !*holder) {
                return false;
              }
              ++m_asks;
              const auto request = common::TryParseObject(std::string(frame->begin(), frame->end()));
              common::Object answer;
              answer.set("op", "find_peer_result");
              answer.set("req_id", request ? request->getString("req_id").value_or("") : "");
              answer.set("version", int64_t{kDhtWireVersion});
              answer.set("peer_id", request ? request->getString("peer_id").value_or("") : "");
              answer.set("records", common::makeArray({}));
              answer.set("closer_peers", DhtCloserPeersToArray({}));
              answer.set("participant", true);
              const std::string body = common::DumpJson(answer);
              (void)(*holder)->Send(std::vector<uint8_t>(body.begin(), body.end()));
              return true;
            });
        r_sessions.push_back(*holder);
      });
    }
    for (uint8_t i = 1; i <= 20; ++i) { // nobody listens there: each dial to them stays in flight until it times out
      const std::string peer_id = pp::amp::PeerIdFromIdentityKey(pp::amp::ByteVector(1952, i));
      const auto at = pp::amp::FormatAdpMultiaddr(pp::adp::IpEndpoint::V4(10, 0, 9, i, 1000), peer_id);
      if (peer_id.empty() || !at) {
        return false;
      }
      named.push_back({peer_id, *at});
    }
    r.Runtime().SetProtocolHandler(
        kDhtProtocolId, [this](pp::amp::LinkHandle, const std::string& remote, const uint32_t channel_id) {
          auto holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
          *holder = r.Runtime().BindChannel(
              remote, channel_id, pp::amp::ControlJsonChannelPolicy(), [this, holder](Roe<std::vector<uint8_t>> frame) {
                if (!frame || !*holder) {
                  return false;
                }
                ++r_asked;
                const auto request = common::TryParseObject(std::string(frame->begin(), frame->end()));
                common::Object answer;
                answer.set("op", "find_peer_result");
                answer.set("req_id", request ? request->getString("req_id").value_or("") : "");
                answer.set("version", int64_t{kDhtWireVersion});
                answer.set("peer_id", request ? request->getString("peer_id").value_or("") : "");
                std::vector<common::Value> records;
                if (r_serves_own_record && request && request->getString("peer_id").value_or("") == r.peer_id) {
                  PeerRoutingRecord own;
                  own.peer_id = r.peer_id;
                  own.seq = 1;
                  own.issued_at = static_cast<int64_t>(std::time(nullptr));
                  own.multiaddrs = {r.ma};
                  if (auto signed_own = SignPeerRoutingRecord(own, r.identity.ml_dsa_secret_key)) {
                    signed_own->public_key_b64 = PeerRoutingPublicKeyB64(r.identity.ml_dsa_public_key).valueOr("");
                    records.emplace_back(std::make_shared<common::Object>(PeerRoutingRecordToObject(*signed_own)));
                  }
                }
                answer.set("records", common::makeArray(std::move(records)));
                const std::string target = request ? request->getString("peer_id").value_or("") : "";
                const auto names_it = named_for.find(target);
                const std::vector<DhtCloserPeer>& names = names_it != named_for.end() ? names_it->second : named;
                answer.set("closer_peers", DhtCloserPeersToArray(r_names ? names : std::vector<DhtCloserPeer>{}));
                answer.set("participant", true);
                const std::string body = common::DumpJson(answer);
                (void)(*holder)->Send(std::vector<uint8_t>(body.begin(), body.end()));
                return true;
              });
          r_sessions.push_back(*holder);
        });

    // H as a product runs it: its connectivity wired, its DHT taking part and helping.
    connectivity.emplace();
    MeshConnectivityDeps deps;
    deps.mesh = [this]() { return h.host.get(); };
    connectivity->SetDeps(std::move(deps));
    connectivity->Wire();
    if (!h.host->RegisterEndpoint(r.peer_id, r.ma).isOk() || !x.host->RegisterEndpoint(h.peer_id, h.ma).isOk()) {
      return false;
    }
    AmpDhtProtocolConfig config;
    config.local_peer_id = h.peer_id;
    config.listen_multiaddrs = {h.ma};
    config.current_listen_multiaddrs = [ma = h.ma]() { return std::vector<std::string>{ma}; };
    config.device_signing_secret = h.identity.ml_dsa_secret_key;
    config.device_signing_public = h.identity.ml_dsa_public_key;
    config.query_peer_keys = {r.peer_id};
    config.participate = true;
    config.help = true;
    if (marks) {
      WireDhtReach(config, [this](const std::string& peer_id) { return marks->Facts(peer_id, 0); });
    } else if (wire_reach_held_down) {
      // As a consumer wires it: the DHT's liveness from the host's reach record (held down, gone, the mark).
      WireDhtReach(config, [this](const std::string& peer_id) {
        return connectivity ? connectivity->ReachFacts(peer_id) : PeerReachFacts{};
      });
    }
    h.host->ConfigureAmpDht(std::move(config));
    return true;
  }

  void Pump() {
    h.host->Tick();
    r.host->Tick();
    x.host->Tick();
    if (with_m) {
      m.host->Tick();
    }
    clock->Advance(10);
  }

  void PumpUntil(const std::function<bool()>& done, const int rounds = 2000) {
    for (int i = 0; i < rounds && !done(); ++i) {
      Pump();
    }
  }

  pp::amp::LinkSnapshotEx HToR() { return h.Runtime().SnapshotByPeerId(r.peer_id); }

  ~HelpingHost() {
    r.Runtime().RemoveProtocolHandler(kDhtProtocolId);
    if (with_m) {
      m.Runtime().RemoveProtocolHandler(kDhtProtocolId);
    }
    r_sessions.clear();
    if (connectivity) {
      connectivity->Clear();
    }
    x.host->Stop();
    r.host->Stop();
    h.host->Stop();
    if (with_m) {
      m.host->Stop();
    }
  }
};

TEST(MeshHostDhtHelpTest, AHelpedWalksLinksStayYieldingAndTheHostsOwnLookupIsNeverRefusedForThem) {
  ASSERT_GE(sodium_init(), 0);
  HelpingHost net;
  net.h_waits_out_dials = true; // the walk's dials hold the help load while H's own lookup runs beside it
  ASSERT_TRUE(net.Make());
  // H's start dials R as its own (warming its query peer): that link is the host's. Dropped, so the walk dials anew.
  net.PumpUntil([&] { return net.r_asked > 0; });
  (void)net.h.Runtime().RequestDropLink(net.r.peer_id);
  net.PumpUntil([&] { return !net.h.Runtime().IsConnected(net.r.peer_id); });
  ASSERT_FALSE(net.h.Runtime().IsConnected(net.r.peer_id));
  const size_t r_asked_before = net.r_asked;
  net.r_names = true;

  bool saw_yielding = false;
  bool stayed_yielding = true;
  std::optional<MeshHost::PeerRecordRoe> own;
  int rounds_since_answer = 0;
  common::Object request;
  request.set("op", "find_peer");
  request.set("peer_id", kNobody);
  request.set("walk", true);
  request.set("req_id", "q");
  request.set("version", int64_t{kDhtWireVersion});
  const test::RawJsonReplies replies = test::RawJsonExchange(
      net.x.Runtime(),
      [&] {
        net.Pump();
        if (net.r_asked == r_asked_before) {
          return; // the walk's ask to R has not been answered yet
        }
        const pp::amp::LinkSnapshotEx link = net.HToR();
        if (rounds_since_answer < 100) { // a second of H at full help load, with everything it runs
          saw_yielding = saw_yielding || link.yielding;
          stayed_yielding = stayed_yielding && link.base.phase == pp::amp::PeerLinkPhase::Connected && link.yielding;
        } else if (rounds_since_answer == 100) {
          net.h.host->FindPeerRecord(kNobodyElse, [&own](MeshHost::PeerRecordRoe result) { own = std::move(result); });
        }
        ++rounds_since_answer;
      },
      net.h.peer_id, kDhtProtocolId, {common::DumpJson(request)}, 1, 3000,
      pp::amp::ControlJsonChannelPolicy(std::chrono::milliseconds(kHelpedAskTimeoutMs)));
  ASSERT_EQ(replies.frames.size(), 1u);
  EXPECT_TRUE(saw_yielding) << "the walk dialled R as yielding work";
  EXPECT_TRUE(stayed_yielding) << "nothing H runs on a new link claimed it";

  // Its asks dial peers nobody answers: each waits out its dial (virtual time, about 50 s).
  net.PumpUntil([&] { return own.has_value(); }, 10000);
  ASSERT_TRUE(own.has_value()) << "H's own lookup settled";
  const pp::amp::PeerLinkCapStats caps = net.h.Runtime().CapStats();
  EXPECT_GT(caps.yielding_dials_refused, 0u) << "the walk's dials met their headroom: a full help load";
  EXPECT_EQ(caps.dials_refused_at_cap, 0u) << "the host's own dials were never refused at the cap";
  EXPECT_EQ(caps.dials_refused_table_full, 0u);
  EXPECT_FALSE(net.HToR().yielding) << "the host's own lookup asked R: the link is its own now";
}

// At a full help load (the helped walk's yielding dials at their headroom), the host's own walk still asks M, a peer it
// has never met, held down in its reach record at an address M is not at, where R names it now: the ask is the
// host's own work, never refused for the walk's, and M answers there (docs/DHT.md § 4.2).
TEST(MeshHostDhtHelpTest, AnOwnWalkAtAFullHelpLoadAsksAHeldDownPeerWhereItIsNamed) {
  ASSERT_GE(sodium_init(), 0);
  PeerReachRecord marks;
  HelpingHost net;
  net.h_waits_out_dials = true;
  net.with_m = true;
  net.marks = &marks;
  ASSERT_TRUE(net.Make());
  const std::string m_was_at = *pp::amp::FormatAdpMultiaddr(pp::adp::IpEndpoint::V4(10, 0, 8, 4, 1000), net.m.peer_id);
  marks.NoteFailed(net.m.peer_id, PeerReachFailure::NoAnswer, PeerReachRecord::NowMs(), 0, {m_was_at});
  net.named_for[kNobodyElse] = {{net.m.peer_id, net.m.ma}};
  net.PumpUntil([&] { return net.r_asked > 0; });
  net.r_names = true;

  std::optional<MeshHost::PeerRecordRoe> own;
  int rounds_since_answer = 0;
  const size_t r_asked_before = net.r_asked;
  common::Object request;
  request.set("op", "find_peer");
  request.set("peer_id", kNobody);
  request.set("walk", true);
  request.set("req_id", "q");
  request.set("version", int64_t{kDhtWireVersion});
  const test::RawJsonReplies replies = test::RawJsonExchange(
      net.x.Runtime(),
      [&] {
        net.Pump();
        if (net.r_asked > r_asked_before && rounds_since_answer++ == 100) {
          net.h.host->FindPeerRecord(kNobodyElse, [&own](MeshHost::PeerRecordRoe result) { own = std::move(result); });
        }
      },
      net.h.peer_id, kDhtProtocolId, {common::DumpJson(request)}, 1, 3000,
      pp::amp::ControlJsonChannelPolicy(std::chrono::milliseconds(kHelpedAskTimeoutMs)));
  ASSERT_EQ(replies.frames.size(), 1u);
  net.PumpUntil([&] { return own.has_value(); }, 10000);
  ASSERT_TRUE(own.has_value()) << "H's own lookup settled";
  EXPECT_GT(net.h.Runtime().CapStats().yielding_dials_refused, 0u) << "the walk's dials met their headroom";
  EXPECT_GT(net.m_asks, 0u) << "the host's own walk asked M where R named it";
  AmpDhtProtocol* dht = MeshHostInternal::AmpDht(*net.h.host);
  ASSERT_NE(dht, nullptr);
  EXPECT_EQ(dht->Stats().reach_held_asked_elsewhere, 1u);
}

// A helped walk passes a held-down peer over wherever it is named: R names M, held down at an address M is not at, for
// the asker's target, and M is not asked (an asker's target is no reason to dial it; docs/DHT.md § 4.2).
TEST(MeshHostDhtHelpTest, AHelpedWalkPassesAHeldDownPeerOverWhereverItIsNamed) {
  ASSERT_GE(sodium_init(), 0);
  PeerReachRecord marks;
  HelpingHost net;
  net.with_m = true;
  net.marks = &marks;
  ASSERT_TRUE(net.Make());
  const std::string m_was_at = *pp::amp::FormatAdpMultiaddr(pp::adp::IpEndpoint::V4(10, 0, 8, 4, 1000), net.m.peer_id);
  marks.NoteFailed(net.m.peer_id, PeerReachFailure::NoAnswer, PeerReachRecord::NowMs(), 0, {m_was_at});
  net.named_for[kNobody] = {{net.m.peer_id, net.m.ma}};
  net.PumpUntil([&] { return net.r_asked > 0; });
  net.r_names = true;

  const size_t r_asked_before = net.r_asked;
  common::Object request;
  request.set("op", "find_peer");
  request.set("peer_id", kNobody);
  request.set("walk", true);
  request.set("req_id", "q");
  request.set("version", int64_t{kDhtWireVersion});
  const test::RawJsonReplies replies = test::RawJsonExchange(
      net.x.Runtime(), [&] { net.Pump(); }, net.h.peer_id, kDhtProtocolId, {common::DumpJson(request)}, 1, 3000,
      pp::amp::ControlJsonChannelPolicy(std::chrono::milliseconds(kHelpedAskTimeoutMs)));
  ASSERT_EQ(replies.frames.size(), 1u);
  EXPECT_GT(net.r_asked, r_asked_before) << "the helped walk asked R, which named M";
  net.PumpUntil([] { return false; }, 300);
  EXPECT_EQ(net.m_asks, 0u) << "M, held down, was not asked for the asker";
  AmpDhtProtocol* dht = MeshHostInternal::AmpDht(*net.h.host);
  ASSERT_NE(dht, nullptr);
  EXPECT_EQ(dht->Stats().reach_held_asked_elsewhere, 0u);
  EXPECT_GT(dht->Stats().reach_marks_acted_on, 0u) << "passed over";
}

// A candidate's ping refused by this host's own caps says nothing of the peer (docs/DHT.md § 4.2a): the candidate stays
// for another turn. H's own lookup through R is told of the twenty silent peers; their candidates' pings are yielding
// work, and H's dials leave a yielding one room for one in flight, so the round's other pings are refused here.
// Those candidates stay; only a ping that went out (counted when it ends) and found nobody drops its own.
TEST(MeshHostDhtHelpTest, ACandidatesPingRefusedHereKeepsTheCandidate) {
  ASSERT_GE(sodium_init(), 0);
  HelpingHost net;
  ASSERT_TRUE(net.Make());
  AmpDhtProtocol* dht = MeshHostInternal::AmpDht(*net.h.host);
  ASSERT_NE(dht, nullptr);
  net.PumpUntil([&] { return net.r_asked > 0; });
  const uint64_t refused_before = net.h.Runtime().CapStats().yielding_dials_refused;
  net.r_names = true;
  // Shared with the lookup's answer: it outlives this frame if the lookup is still out at the host's Stop.
  auto own = std::make_shared<std::optional<MeshHost::PeerRecordRoe>>();
  net.h.host->FindPeerRecord(kNobodyElse, [own](MeshHost::PeerRecordRoe result) { *own = std::move(result); });
  size_t most = 0;
  const auto settled = [&] {
    most = std::max(most, dht->RoutingTable().CandidateCount());
    if (most > 0) {
      net.r_names = false; // no walk names them again: what is left is what the pings left
    }
    return own->has_value() && net.h.Runtime().CapStats().yielding_dials_refused > refused_before;
  };
  net.PumpUntil(settled, 10000); // its asks wait out their dials to the silent peers
  ASSERT_TRUE(own->has_value()) << "H's own lookup settled";
  ASSERT_GT(most, 1u) << "the lookup's hints, one a bucket from R";
  ASSERT_GT(net.h.Runtime().CapStats().yielding_dials_refused, refused_before) << "pings refused here";
  net.PumpUntil([&] { return false; }, 500); // a ping sent meets its dial's end
  EXPECT_EQ(dht->RoutingTable().CandidateCount() + dht->Stats().candidate_pings, most)
      << "only a ping sent took its candidate; those refused here stay";
  EXPECT_EQ(dht->Stats().candidates_admitted, 0u);
}

// A helped walk's failed dial takes nobody out of the table and holds nobody down (§ 8.2): R, in H's table, has gone
// silent; the walk's ask of it gives up (yielding work, Amp's short budget), and H's reach record takes nothing from it.
// R stays in the table through a sweep, and H's own dial to it, once R answers again, is not refused.
TEST(MeshHostDhtHelpTest, AHelpedWalksFailedDialLeavesThePeerInTheTableAndTheHostsOwnDialAllowed) {
  ASSERT_GE(sodium_init(), 0);
  HelpingHost net;
  net.r_serves_own_record = true;
  net.wire_reach_held_down = true;
  ASSERT_TRUE(net.Make());
  AmpDhtProtocol* dht = MeshHostInternal::AmpDht(*net.h.host);
  ASSERT_NE(dht, nullptr);
  net.PumpUntil([&] { return net.r_asked > 0; });
  std::optional<MeshHost::PeerRecordRoe> found_r; // H's own lookup of R: R answers with its record, H admits R
  net.h.host->FindPeerRecord(net.r.peer_id, [&](MeshHost::PeerRecordRoe result) { found_r = std::move(result); });
  net.PumpUntil([&] { return found_r.has_value() && dht->RoutingTable().Contains(net.r.peer_id); });
  ASSERT_TRUE(dht->RoutingTable().Contains(net.r.peer_id)) << "R is in H's table";
  (void)net.h.Runtime().RequestDropLink(net.r.peer_id);
  net.PumpUntil([&] { return !net.h.Runtime().IsConnected(net.r.peer_id); });
  ASSERT_FALSE(net.h.Runtime().IsConnected(net.r.peer_id));

  std::vector<pp::amp::LinkEvent> failed;
  net.h.Runtime().AddLinkEventListener([&](const pp::amp::LinkEvent& e) {
    if (e.kind == pp::amp::LinkEvent::Kind::DialFailed && e.peer_id == net.r.peer_id) {
      failed.push_back(e);
    }
  });
  net.r.io->SetDropRate(1.0); // R has gone silent (or is only slow): nothing it sends reaches H
  common::Object request;
  request.set("op", "find_peer");
  request.set("peer_id", kNobody);
  request.set("walk", true);
  request.set("req_id", "q");
  request.set("version", int64_t{kDhtWireVersion});
  const test::RawJsonReplies replies = test::RawJsonExchange(
      net.x.Runtime(), [&] { net.Pump(); }, net.h.peer_id, kDhtProtocolId, {common::DumpJson(request)}, 1, 3000,
      pp::amp::ControlJsonChannelPolicy(std::chrono::milliseconds(kHelpedAskTimeoutMs)));
  ASSERT_EQ(replies.frames.size(), 1u);
  net.PumpUntil([&] { return !failed.empty(); });
  ASSERT_FALSE(failed.empty()) << "the walk's dial to R failed";
  EXPECT_TRUE(failed.front().yielding) << "as yielding work";

  EXPECT_NE(net.connectivity->ReachFacts(net.r.peer_id).state, PeerReachState::Down) << "the reach record took nothing";
  dht->SweepHeldDown();
  EXPECT_TRUE(dht->RoutingTable().Contains(net.r.peer_id)) << "nobody taken out of the table";

  net.r.io->SetDropRate(0.0);
  std::optional<pp::amp::LinkErr> own;
  net.h.Runtime().EnsureAssociation(net.r.peer_id,
                                    [&](pp::amp::LinkRoe r) { own = r ? pp::amp::LinkErr::Ok : r.error().GetCode(); });
  net.PumpUntil([&] { return own.has_value(); });
  ASSERT_TRUE(own.has_value());
  EXPECT_EQ(*own, pp::amp::LinkErr::Ok) << "H's own dial to R is not held back by the walk's give-up";
}

} // namespace
} // namespace pp::mesh
