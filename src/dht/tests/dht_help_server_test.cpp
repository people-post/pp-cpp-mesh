#include "mesh/dht/AmpDhtProtocol.h"

#include "common/SettledWait.h"
#include "common/ValueJson.h"
#include "mesh/testing/mesh_triple_harness.h"
#include "mesh/testing/raw_json_exchange.h"

#include "amp/link/InboundReply.h"

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <tuple>
#include <vector>

// A helper walks for askers (docs/DHT.md § 8.2): A asks B by hand, as any asker's build would; B helps and knows R.
namespace pp::mesh {
namespace {

const std::string kNobody = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";
const std::string kNobodyElse = "QmXoypizjW3WknFiJnKLwHCnL72vedxjQkDDP1mXWo6uco";

struct Helper {
  std::unique_ptr<test::AmpMeshTripleHarness> h;
  std::unique_ptr<AmpDhtProtocol> r;
  std::unique_ptr<AmpDhtProtocol> b;

  /** B helps (or not) and has R in its table; A can reach B. */
  static Helper Make(const bool help, const std::function<void(AmpDhtProtocolConfig&)>& tune = {}) {
    Helper out;
    auto created = test::AmpMeshTripleHarness::Create();
    EXPECT_TRUE(static_cast<bool>(created)) << created.error().message;
    out.h = std::move(*created);
    test::AmpMeshTripleHarness& h = *out.h;
    EXPECT_TRUE(static_cast<bool>(h.runtime_a->RegisterEndpoint(h.peer_id_b, h.ma_b)));
    EXPECT_TRUE(static_cast<bool>(h.runtime_b->RegisterEndpoint(h.peer_id_r, h.ma_r)));
    const DhtClocks clocks{.steady_ms = [clock = h.clock] { return clock->NowMs(); }};
    out.r = std::make_unique<AmpDhtProtocol>(*h.runtime_r, AmpDhtProtocol::WorkerPost{}, clocks);
    out.b = std::make_unique<AmpDhtProtocol>(*h.runtime_b, AmpDhtProtocol::WorkerPost{}, clocks);
    const auto config_for = [](const std::string& peer_id, const std::string& ma, const pp::amp::MshIdentity& id,
                               std::vector<std::string> query_peers) {
      AmpDhtProtocolConfig cfg;
      cfg.local_peer_id = peer_id;
      cfg.listen_multiaddrs = {ma};
      cfg.device_signing_secret = id.ml_dsa_secret_key;
      cfg.device_signing_public = id.ml_dsa_public_key;
      cfg.query_peer_keys = std::move(query_peers);
      cfg.participate = true;
      return cfg;
    };
    AmpDhtProtocolConfig cfg_r = config_for(h.peer_id_r, h.ma_r, h.relay, {});
    // R keeps its own record from its first publish, which reaches nobody; then its gate closes, so the record is in
    // no other store and only R answers with it.
    auto r_publishes = std::make_shared<std::atomic<bool>>(true);
    cfg_r.may_publish = [r_publishes] { return r_publishes->load(); };
    out.r->Configure(cfg_r);
    out.r->Start();
    AmpDhtProtocolConfig cfg_b = config_for(h.peer_id_b, h.ma_b, h.bob, {h.peer_id_r});
    cfg_b.help = help;
    if (tune) {
      tune(cfg_b);
    }
    out.b->Configure(cfg_b);
    out.b->Start();
    h.PumpUntil([&] { return out.b->RoutingTable().Contains(h.peer_id_r); }, 4000);
    EXPECT_TRUE(out.b->RoutingTable().Contains(h.peer_id_r));
    r_publishes->store(false);
    return out;
  }

  Helper() = default;
  Helper(Helper&&) = default;
  ~Helper() {
    if (b) {
      b->Stop();
    }
    if (r) {
      r->Stop();
    }
  }

  /** A asks B one request and reads the answer. */
  common::Object Ask(common::Object request, const size_t max_rounds = 4000) {
    request.set("req_id", "q");
    request.set("version", int64_t{kDhtWireVersion});
    const test::RawJsonReplies replies = test::RawJsonExchange(
        *h->runtime_a, [this] { h->PumpAll(); }, h->peer_id_b, kDhtProtocolId, {common::DumpJson(request)}, 1,
        max_rounds, pp::amp::ControlJsonChannelPolicy(std::chrono::milliseconds(kHelpedAskTimeoutMs)));
    EXPECT_EQ(replies.frames.size(), 1u);
    if (replies.frames.empty()) {
      return {};
    }
    auto answer = common::TryParseObject(replies.frames.front());
    EXPECT_TRUE(answer.has_value()) << replies.frames.front();
    return answer.value_or(common::Object{});
  }

  common::Object FindPeer(const std::string& target, std::optional<common::Value> walk) {
    common::Object request;
    request.set("op", "find_peer");
    request.set("peer_id", target);
    if (walk) {
      request.set("walk", *walk);
    }
    return Ask(std::move(request));
  }
};

size_t RecordsIn(const common::Object& answer) {
  const common::Array* records = answer.getArray("records");
  return records ? records->elements.size() : 0;
}

std::vector<std::tuple<std::string, std::string, int64_t>> TableOf(const AmpDhtProtocol& node) {
  std::vector<std::tuple<std::string, std::string, int64_t>> rows;
  const DhtRoutingTable& table = node.RoutingTable();
  for (const DhtContact& contact : table.Closest(table.SelfKey(), table.Size())) {
    rows.emplace_back(contact.peer_id, contact.multiaddr, contact.last_heard_ms);
  }
  return rows;
}

TEST(DhtHelpServerTest, AHelperWalksForAnAskerAndKeepsWhatItFoundForItsOwn) {
  Helper helper = Helper::Make(true);
  const std::string& r = helper.h->peer_id_r;

  common::Object ping;
  ping.set("op", "ping");
  EXPECT_TRUE(helper.Ask(ping).getIf<bool>("helps").value_or(false));

  // B found R for itself while warming its query peers; that is never served to others (§ 8.6).
  const common::Object plain = helper.FindPeer(r, std::nullopt);
  EXPECT_EQ(plain.getString("op").value_or(""), "find_peer_result");
  EXPECT_EQ(RecordsIn(plain), 0u);
  EXPECT_TRUE(plain.getIf<bool>("helps").value_or(false));
  EXPECT_FALSE(plain.getIf<bool>("walked").has_value()) << "no walk was asked for";

  const common::Object walked = helper.FindPeer(r, common::Value(true));
  EXPECT_EQ(RecordsIn(walked), 1u) << common::DumpJson(walked);
  EXPECT_TRUE(walked.getIf<bool>("walked").value_or(false));
  const common::Array* hints = walked.getArray("closer_peers");
  EXPECT_TRUE(hints && hints->elements.empty()) << "an asker that set walk follows no hints";
  EXPECT_EQ(helper.b->Stats().help_walks_strangers, 1u);
  EXPECT_EQ(helper.b->Stats().find_peer_issued, 1u) << "a walk for an asker is not one of the host's lookups";

  const common::Object again = helper.FindPeer(r, common::Value(true));
  EXPECT_EQ(RecordsIn(again), 1u);
  EXPECT_FALSE(again.getIf<bool>("walked").value_or(true)) << "found for this asker before: no new walk";
  EXPECT_EQ(helper.b->Stats().help_answered_held, 1u);
  EXPECT_EQ(helper.b->Stats().help_walks_strangers, 1u);

  // `walk` of another type reads as absent (§ 8.1).
  const common::Object odd = helper.FindPeer(kNobody, common::Value(std::string("yes")));
  EXPECT_FALSE(odd.getIf<bool>("walked").has_value());
  EXPECT_EQ(helper.b->Stats().help_walks_strangers, 1u);
  EXPECT_EQ(helper.b->Stats().help_in_flight, 0u);
}

// An asker chooses a helped walk's target, so it must not choose what the helper's table learns (§ 8.2).
TEST(DhtHelpServerTest, AHelpedWalkLeavesTheTableAsItWas) {
  Helper helper = Helper::Make(true);
  helper.h->clock->Advance(5000);
  const auto before = TableOf(*helper.b);
  ASSERT_FALSE(before.empty());

  const common::Object missed = helper.FindPeer(kNobody, common::Value(true));
  EXPECT_EQ(missed.getString("op").value_or(""), "find_peer_result") << common::DumpJson(missed);
  EXPECT_EQ(RecordsIn(missed), 0u);
  EXPECT_TRUE(missed.getIf<bool>("walked").value_or(false)) << "walked, and nobody had it";
  EXPECT_EQ(TableOf(*helper.b), before) << "R answered the walk; the table did not hear it";

  const common::Object held = helper.FindPeer(kNobody, common::Value(true));
  EXPECT_TRUE(held.getIf<bool>("walked").value_or(false)) << "this asker's miss, still cached";
  EXPECT_EQ(helper.b->Stats().help_answered_held, 1u);

  // The host's own lookup does teach the table: R's answer is heard.
  SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
  helper.b->FindPeer(kNobodyElse, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
  helper.h->PumpUntil([&] { return wait.IsSettled(); }, 4000);
  ASSERT_TRUE(wait.IsSettled());
  EXPECT_NE(TableOf(*helper.b), before);
}

TEST(DhtHelpServerTest, AServerThatDoesNotHelpSaysSo) {
  Helper helper = Helper::Make(false);
  common::Object ping;
  ping.set("op", "ping");
  const common::Object pong = helper.Ask(ping);
  ASSERT_TRUE(pong.getIf<bool>("helps").has_value());
  EXPECT_FALSE(*pong.getIf<bool>("helps"));

  const common::Object answer = helper.FindPeer(kNobody, common::Value(true));
  EXPECT_EQ(answer.getString("op").value_or(""), "find_peer_result");
  EXPECT_FALSE(answer.getIf<bool>("helps").value_or(true));
  EXPECT_FALSE(answer.getIf<bool>("walked").value_or(false)) << "it did not walk";
  EXPECT_FALSE(helper.b->Stats().help);
}

TEST(DhtHelpServerTest, AnAskerOverItsLimitIsToldWhenToComeBack) {
  Helper helper = Helper::Make(true, [](AmpDhtProtocolConfig& cfg) { cfg.help_limits.asker_per_minute = 1; });
  EXPECT_TRUE(helper.FindPeer(kNobody, common::Value(true)).getIf<bool>("walked").value_or(false));
  const common::Object refused = helper.FindPeer(kNobodyElse, common::Value(true));
  EXPECT_EQ(refused.getString("op").value_or(""), "error");
  EXPECT_EQ(refused.getString("code").value_or(""), "rate_limited");
  const int64_t retry = refused.getIf<int64_t>("retry_after_ms").value_or(0);
  EXPECT_GT(retry, 0);
  EXPECT_LE(retry, 60'000);
  EXPECT_EQ(helper.b->Stats().help_refused_asker, 1u);
}

// R takes B's ask and never answers; B's ask would wait 20 s. The answer leaves at 8 s from the ask's arrival: on a
// channel whose server side waits 12 s (kDhtServeReadTimeoutMs), so it is not reset first, and over a link the
// channel holds up meanwhile, though the asker keeps no cadence on it (Amp lets a link go after 5 s silent).
TEST(DhtHelpServerTest, AHelpedWalkIsAnsweredAtItsDeadline) {
  Helper helper = Helper::Make(true, [](AmpDhtProtocolConfig& cfg) { cfg.tunables.find_peer_timeout_ms = 20'000; });
  // R holds the link up (as a server still working would), so only the deadline can end B's walk.
  pp::amp::ChannelPolicy holding =
      pp::amp::InboundReplyPolicy(pp::amp::ControlJsonChannelPolicy(std::chrono::seconds(30)));
  holding.keepalive = pp::amp::KeepaliveTier::Warm;
  std::vector<std::shared_ptr<pp::amp::ChannelSession>> silent;
  helper.h->runtime_r->SetProtocolHandler(
      kDhtProtocolId, [&](pp::amp::LinkHandle, const std::string& remote_peer_id, const uint32_t channel_id) {
        silent.push_back(helper.h->runtime_r->BindChannel(remote_peer_id, channel_id, holding,
                                                          [](Roe<std::vector<uint8_t>>) { return true; }));
      });
  const int64_t asked_at = helper.h->clock->NowMs();
  common::Object request;
  request.set("op", "find_peer");
  request.set("peer_id", kNobody);
  request.set("walk", true);
  const common::Object answer = helper.Ask(std::move(request), 20'000);
  const int64_t answered_after = helper.h->clock->NowMs() - asked_at;
  EXPECT_EQ(answer.getString("op").value_or(""), "find_peer_result") << common::DumpJson(answer);
  EXPECT_TRUE(answer.getIf<bool>("walked").value_or(false));
  EXPECT_FALSE(silent.empty()) << "R took B's ask";
  EXPECT_GE(answered_after, kHelpWalkDeadlineMs);
  EXPECT_LT(answered_after, kDhtServeReadTimeoutMs);
  EXPECT_EQ(helper.b->Stats().help_deadline_answers, 1u);
  EXPECT_EQ(helper.b->Stats().help_in_flight, 0u) << "its slot went with the answer";
  helper.h->runtime_r->SetProtocolHandler(kDhtProtocolId, {});
}

} // namespace
} // namespace pp::mesh
