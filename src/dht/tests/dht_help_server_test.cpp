#include "mesh/dht/AmpDhtProtocol.h"
#include "mesh/shared/JobBookings.h"
#include "mesh/dht/DhtRecordCodec.h"

#include "common/SettledWait.h"
#include "common/ValueJson.h"
#include "mesh/testing/mesh_triple_harness.h"
#include "mesh/testing/raw_json_exchange.h"

#include "amp/link/InboundReply.h"
#include "amp/link/LinkEvents.h"
#include "amp/link/PeerId.h"
#include "common/Utilities.h"
#include "crypto/MlDsa.h"

#include <gtest/gtest.h>

#include <algorithm>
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
  /** R's publish gate: open for its first publish, closed after Make. */
  std::shared_ptr<std::atomic<bool>> r_publishes = std::make_shared<std::atomic<bool>>(true);
  AmpDhtProtocolConfig cfg_r; // R's, as configured

  /** B helps (or not) and has R in its table; A can reach B. */
  static Helper Make(const bool help, const std::function<void(AmpDhtProtocolConfig&)>& tune = {},
                     const std::function<void(pp::amp::PeerLinkConfig&)>& tune_b_links = {}) {
    Helper out;
    auto created = test::AmpMeshTripleHarness::Create(tune_b_links);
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
    out.cfg_r = config_for(h.peer_id_r, h.ma_r, h.relay, {});
    AmpDhtProtocolConfig& cfg_r = out.cfg_r;
    // R keeps its own record from its first publish, which reaches nobody; then its gate closes, so the record is in
    // no other store and only R answers with it.
    auto r_publishes = out.r_publishes;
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
    if (h && !silent.empty()) {
      h->runtime_r->SetProtocolHandler(kDhtProtocolId, {});
    }
    if (b) {
      b->Stop();
    }
    if (r) {
      r->Stop();
    }
  }

  /** The keepalive tier B keeps its link to A at now. */
  pp::amp::KeepaliveTier TierToAsker() const { return h->runtime_b->SnapshotByPeerId(h->peer_id_a).keepalive_tier; }

  /** A sends B one request by hand; `each_round` runs after every pump while it waits (it may stop B). */
  test::RawJsonReplies Exchange(common::Object request, const size_t max_rounds,
                                const std::function<void(size_t)>& each_round = {}) {
    request.set("req_id", "q");
    request.set("version", int64_t{kDhtWireVersion});
    size_t round = 0;
    return test::RawJsonExchange(
        *h->runtime_a,
        [&] {
          h->PumpAll();
          if (each_round) {
            each_round(round);
          }
          ++round;
        },
        h->peer_id_b, kDhtProtocolId, {common::DumpJson(request)}, 1, max_rounds,
        pp::amp::ControlJsonChannelPolicy(std::chrono::milliseconds(kHelpedAskTimeoutMs)));
  }

  /** A asks B one request and reads the answer. */
  common::Object Ask(common::Object request, const size_t max_rounds = 4000,
                     const std::function<void(size_t)>& each_round = {}) {
    const test::RawJsonReplies replies = Exchange(std::move(request), max_rounds, each_round);
    EXPECT_EQ(replies.frames.size(), 1u);
    if (replies.frames.empty()) {
      return {};
    }
    auto answer = common::TryParseObject(replies.frames.front());
    EXPECT_TRUE(answer.has_value()) << replies.frames.front();
    return answer.value_or(common::Object{});
  }

  static common::Object FindPeerRequest(const std::string& target, std::optional<common::Value> walk) {
    common::Object request;
    request.set("op", "find_peer");
    request.set("peer_id", target);
    if (walk) {
      request.set("walk", *walk);
    }
    return request;
  }

  common::Object FindPeer(const std::string& target, std::optional<common::Value> walk) {
    return Ask(FindPeerRequest(target, std::move(walk)));
  }

  /** R takes B's asks and never answers, and holds its link up (as a server still working would). */
  void SilenceR() {
    pp::amp::ChannelPolicy holding =
        pp::amp::InboundReplyPolicy(pp::amp::ControlJsonChannelPolicy(std::chrono::seconds(30)));
    holding.keepalive = pp::amp::KeepaliveTier::Warm;
    h->runtime_r->SetProtocolHandler(
        kDhtProtocolId,
        [this, holding](pp::amp::LinkHandle, const std::string& remote_peer_id, const uint32_t channel_id) {
          silent.push_back(h->runtime_r->BindChannel(remote_peer_id, channel_id, holding,
                                                     [](Roe<std::vector<uint8_t>>) { return true; }));
        });
  }
  std::vector<std::shared_ptr<pp::amp::ChannelSession>> silent;

  /** Asks R answered through RNames. */
  std::shared_ptr<std::atomic<size_t>> r_named_answers = std::make_shared<std::atomic<size_t>>(0);

  /** R answers every ask with `records`, naming `named` as closer (the handler is cleared at the end). */
  void RNames(std::vector<DhtCloserPeer> named, std::vector<PeerRoutingRecord> records = {}) {
    pp::amp::AmpRuntime& r_runtime = *h->runtime_r;
    r_runtime.SetProtocolHandler(
        kDhtProtocolId, [this, &r_runtime, named, records](pp::amp::LinkHandle, const std::string& remote_peer_id,
                                                           const uint32_t channel_id) {
          auto holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
          *holder = r_runtime.BindChannel(
              remote_peer_id, channel_id, pp::amp::ControlJsonChannelPolicy(),
              [holder, named, records, answers = r_named_answers](Roe<std::vector<uint8_t>> frame) {
                if (!frame || !*holder) {
                  return false;
                }
                answers->fetch_add(1);
                const auto request = common::TryParseObject(std::string(frame->begin(), frame->end()));
                common::Object answer;
                answer.set("op", "find_peer_result");
                answer.set("req_id", request ? request->getString("req_id").value_or("") : "");
                answer.set("version", int64_t{kDhtWireVersion});
                answer.set("peer_id", request ? request->getString("peer_id").value_or("") : "");
                std::vector<common::Value> listed;
                for (const PeerRoutingRecord& record : records) {
                  listed.emplace_back(std::make_shared<common::Object>(PeerRoutingRecordToObject(record)));
                }
                answer.set("records", common::makeArray(std::move(listed)));
                answer.set("closer_peers", DhtCloserPeersToArray(named));
                answer.set("participant", true);
                const std::string body = common::DumpJson(answer);
                (void)(*holder)->Send(std::vector<uint8_t>(body.begin(), body.end()));
                return true;
              });
          silent.push_back(*holder);
        });
  }

  /** R's own record again, at `seq`, signed with R's key: as R would publish it later. */
  PeerRoutingRecord RRecordAt(const int64_t seq) const {
    PeerRoutingRecord record = r->LocalRecord(h->peer_id_r).value_or(PeerRoutingRecord{});
    EXPECT_FALSE(record.peer_id.empty());
    record.seq = seq;
    record.signature_b64.clear();
    auto signed_record = SignPeerRoutingRecord(std::move(record), h->relay.ml_dsa_secret_key);
    EXPECT_TRUE(static_cast<bool>(signed_record));
    return signed_record.valueOr(PeerRoutingRecord{});
  }

  /** `n` peers nobody answers as, at R's address (a dial to them reaches R, which proves another PeerId). */
  std::vector<DhtCloserPeer> NamedAtR(const uint8_t n) const {
    std::vector<DhtCloserPeer> named;
    for (uint8_t i = 1; i <= n; ++i) {
      const std::string peer_id = pp::amp::PeerIdFromIdentityKey(pp::amp::ByteVector(1952, i));
      const auto at_r = pp::amp::FormatAdpMultiaddr(h->addr_r, peer_id);
      EXPECT_FALSE(peer_id.empty());
      EXPECT_TRUE(static_cast<bool>(at_r));
      named.push_back({peer_id, at_r.valueOr("")});
    }
    return named;
  }

  /** Pumps `rounds` times; true when B's link to A was above cold at none of them. */
  bool StaysCold(const size_t rounds) {
    bool cold = true;
    for (size_t i = 0; i < rounds; ++i) {
      h->PumpAll();
      cold = cold && TierToAsker() == pp::amp::KeepaliveTier::None;
    }
    return cold;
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

// A helper answers an asker's repeats from memory for as long as a miss is kept; one after that is the asker's lookup
// after a miss, and the helper walks past what it found for it (§ 8.2).
TEST(DhtHelpServerTest, AHelperAnswersFromMemoryForAMinuteThenWalksPastIt) {
  Helper helper = Helper::Make(true);
  const std::string& r = helper.h->peer_id_r;
  const auto seq_in = [](const common::Object& answer) -> int64_t {
    const common::Array* records = answer.getArray("records");
    const common::Object* record =
        records && records->elements.size() == 1 ? common::asObject(records->elements[0]) : nullptr;
    return record ? record->getIf<int64_t>("seq").value_or(-1) : -1;
  };
  // Time passes a second at a time, pumped, so the links live through it as they would.
  const auto pass = [&helper](int64_t ms) {
    for (; ms > 0; ms -= 1000) {
      helper.h->clock->Advance(std::min<int64_t>(ms, 1000));
      helper.h->PumpAll();
    }
  };

  const common::Object first = helper.FindPeer(r, common::Value(true));
  const int64_t first_seq = seq_in(first);
  ASSERT_GT(first_seq, 0) << common::DumpJson(first);
  EXPECT_TRUE(first.getIf<bool>("walked").value_or(false));

  pass(DhtClient::kNotFoundCacheMs - 5000); // inside the minute, with room for the pumps' steps
  const common::Object held = helper.FindPeer(r, common::Value(true));
  EXPECT_EQ(seq_in(held), first_seq);
  EXPECT_FALSE(held.getIf<bool>("walked").value_or(true)) << "inside the minute: from memory";
  EXPECT_EQ(helper.b->Stats().help_walks_strangers, 1u);

  pass(6000);
  const common::Object again = helper.FindPeer(r, common::Value(true));
  EXPECT_EQ(seq_in(again), first_seq) << "nothing newer: the one held answers";
  EXPECT_TRUE(again.getIf<bool>("walked").value_or(false)) << "the minute is over: walked past it";
  EXPECT_EQ(helper.b->Stats().help_walks_strangers, 2u);
  const common::Object repeat = helper.FindPeer(r, common::Value(true));
  EXPECT_FALSE(repeat.getIf<bool>("walked").value_or(true)) << "that walk renewed the minute";
  EXPECT_EQ(helper.b->Stats().help_walks_strangers, 2u);

  // R answers a newer record of its own now (as after a publish the helper's store never took): the next walk, a
  // minute on, finds it.
  helper.RNames({}, {helper.RRecordAt(first_seq + 1)});
  pass(DhtClient::kNotFoundCacheMs + 1000);
  const common::Object newer = helper.FindPeer(r, common::Value(true));
  EXPECT_EQ(seq_in(newer), first_seq + 1) << common::DumpJson(newer);
  EXPECT_TRUE(newer.getIf<bool>("walked").value_or(false));
  EXPECT_EQ(helper.b->Stats().help_walks_strangers, 3u);

  // An older copy (a holder behind) is passed over: the walk never answers below what it found for this asker.
  helper.RNames({}, {helper.RRecordAt(first_seq)});
  pass(DhtClient::kNotFoundCacheMs + 1000);
  const common::Object older = helper.FindPeer(r, common::Value(true));
  EXPECT_EQ(seq_in(older), first_seq + 1) << common::DumpJson(older);
  EXPECT_TRUE(older.getIf<bool>("walked").value_or(false));
  EXPECT_EQ(helper.b->Stats().help_walks_strangers, 4u);
}

// A host's own lookup after a dial to what it holds failed (§ 4.4): the held record does not answer it; a newer one
// does, else the held one with `nothing_newer`, and one such walk a target runs a minute.
TEST(DhtHelpServerTest, AHostsLookupAfterAMissWalksPastWhatItHolds) {
  Helper helper = Helper::Make(true);
  const std::string& r = helper.h->peer_id_r;
  const auto after_miss = [&helper](const std::string& target, const bool after) {
    SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
    auto done = [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); };
    if (after) {
      helper.b->FindPeerAfterMiss(target, done);
    } else {
      helper.b->FindPeer(target, done);
    }
    helper.h->PumpUntil([&] { return wait.IsSettled(); }, 4000);
    EXPECT_TRUE(wait.IsSettled());
    return wait.Wait(std::chrono::seconds(1), AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::Timeout, "unsettled"));
  };
  const auto pass = [&helper](int64_t ms) {
    for (; ms > 0; ms -= 1000) {
      helper.h->clock->Advance(std::min<int64_t>(ms, 1000));
      helper.h->PumpAll();
    }
  };
  const std::optional<PeerRoutingRecord> held = helper.b->LocalRecord(r);
  ASSERT_TRUE(held.has_value()) << "B found R while warming its query peers";
  const uint64_t issued = helper.b->Stats().find_peer_issued;

  const auto none_newer = after_miss(r, true);
  ASSERT_TRUE(static_cast<bool>(none_newer)) << none_newer.error().message;
  EXPECT_TRUE(none_newer->nothing_newer);
  EXPECT_EQ(none_newer->record.seq, held->seq);
  EXPECT_EQ(helper.b->Stats().find_peer_issued, issued + 1) << "walked: the held record did not answer it";
  EXPECT_EQ(helper.b->Stats().after_miss_lookups, 1u);
  EXPECT_EQ(helper.b->Stats().after_miss_nothing_newer, 1u);

  const auto paced = after_miss(r, true);
  ASSERT_TRUE(static_cast<bool>(paced));
  EXPECT_TRUE(paced->nothing_newer) << "inside the minute: the held one, at once";
  EXPECT_EQ(helper.b->Stats().find_peer_issued, issued + 1);
  EXPECT_EQ(helper.b->Stats().after_miss_lookups, 1u);
  EXPECT_EQ(helper.b->Stats().after_miss_nothing_newer, 2u);

  const auto plain = after_miss(r, false);
  ASSERT_TRUE(static_cast<bool>(plain)) << "nothing newer is no miss: the held record still answers a lookup";
  EXPECT_FALSE(plain->nothing_newer);
  EXPECT_EQ(plain->record.seq, held->seq);

  const auto nobody = after_miss(kNobody, true);
  EXPECT_FALSE(static_cast<bool>(nobody)) << "nothing held: an ordinary lookup, and a miss";
  EXPECT_EQ(helper.b->Stats().after_miss_lookups, 1u);

  // A minute on, R answers a newer record of its own: the walk finds it, and the host keeps it.
  helper.RNames({}, {helper.RRecordAt(held->seq + 1)});
  pass(DhtClient::kNotFoundCacheMs);
  const auto newer = after_miss(r, true);
  ASSERT_TRUE(static_cast<bool>(newer)) << newer.error().message;
  EXPECT_FALSE(newer->nothing_newer);
  EXPECT_EQ(newer->record.seq, held->seq + 1);
  EXPECT_EQ(helper.b->LocalRecord(r).value_or(PeerRoutingRecord{}).seq, held->seq + 1);
  EXPECT_EQ(helper.b->Stats().after_miss_lookups, 2u);
  EXPECT_EQ(helper.b->Stats().after_miss_nothing_newer, 2u);
}

// A lookup after a miss that nobody answered says nothing about the target: the next one, inside the minute, walks
// (docs/DHT.md § 4.4).
TEST(DhtHelpServerTest, ALookupAfterAMissNobodyAnsweredLeavesTheMinutesTurn) {
  Helper helper = Helper::Make(true);
  test::AmpMeshTripleHarness& h = *helper.h;
  const std::string& r = h.peer_id_r;
  const auto after_miss = [&helper, &h](const std::string& target) {
    SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
    helper.b->FindPeerAfterMiss(target,
                                [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
    h.PumpUntil([&] { return wait.IsSettled(); }, 30'000);
    EXPECT_TRUE(wait.IsSettled());
    return wait.Wait(std::chrono::seconds(1), AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::Timeout, "unsettled"));
  };
  ASSERT_TRUE(helper.b->LocalRecord(r).has_value()) << "B found R while warming its query peers";
  const uint64_t issued = helper.b->Stats().find_peer_issued;

  h.io_b->SetDropRate(1.0); // B's own network is gone: its walk hears nobody
  const auto unheard = after_miss(r);
  EXPECT_FALSE(static_cast<bool>(unheard)) << "nobody answered: no word on R, not nothing_newer";
  EXPECT_EQ(helper.b->Stats().after_miss_lookups, 1u);
  EXPECT_EQ(helper.b->Stats().after_miss_nothing_newer, 0u);

  h.io_b->SetDropRate(0.0);
  (void)after_miss(r);
  EXPECT_EQ(helper.b->Stats().after_miss_lookups, 2u) << "inside the minute, and it walked again";
  EXPECT_EQ(helper.b->Stats().find_peer_issued, issued + 2);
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
  EXPECT_EQ(helper.b->RoutingTable().CandidateCount(), 0u) << "nor took its hints as candidates (§ 4.2a)";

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
  helper.SilenceR();
  const int64_t asked_at = helper.h->clock->NowMs();
  pp::amp::KeepaliveTier while_waiting = pp::amp::KeepaliveTier::None;
  const common::Object answer =
      helper.Ask(Helper::FindPeerRequest(kNobody, common::Value(true)), 20'000, [&](const size_t round) {
        if (round == 4000) {
          while_waiting = helper.TierToAsker();
        }
      });
  const int64_t answered_after = helper.h->clock->NowMs() - asked_at;
  EXPECT_EQ(answer.getString("op").value_or(""), "find_peer_result") << common::DumpJson(answer);
  EXPECT_FALSE(answer.getIf<bool>("walked").value_or(true)) << "unfinished says nothing of the target";
  EXPECT_TRUE(answer.getIf<bool>("unfinished").value_or(false));
  EXPECT_EQ(RecordsIn(answer), 0u);
  EXPECT_FALSE(helper.silent.empty()) << "R took B's ask";
  EXPECT_GE(answered_after, kHelpWalkDeadlineMs);
  EXPECT_LT(answered_after, kDhtServeReadTimeoutMs);
  EXPECT_EQ(helper.b->Stats().help_deadline_answers, 1u);
  EXPECT_EQ(helper.b->Stats().help_in_flight, 0u) << "its slot went with the answer";
  EXPECT_EQ(while_waiting, pp::amp::KeepaliveTier::Warm) << "the waiting ask held its link";
  helper.h->PumpUntil([&] { return helper.TierToAsker() == pp::amp::KeepaliveTier::None; }, 200);
  EXPECT_EQ(helper.TierToAsker(), pp::amp::KeepaliveTier::None) << "the answer let it go";
}

// The deadline answer comes 8 s into the ask, after the link has been quiet for longer than Amp's cold window: the
// asker said nothing after its ask, and the held link's keepalive was echoed at its start. The answer ends the hold.
// Here the helper's first sends around the answer are lost (a busy uplink, a lost datagram), so it has to be sent
// again after the hold ended: the link let go keeps the cold window from the let-go (Amp v9.20), and the answer
// arrives. Before, the link was judged from its last packet heard, dropped at the next sweep, and the answer lost.
TEST(DhtHelpServerTest, AnAnswerAfterAQuietWaitReachesTheAskerWhenItMustBeSentAgain) {
  Helper helper = Helper::Make(true, [](AmpDhtProtocolConfig& cfg) { cfg.tunables.find_peer_timeout_ms = 20'000; });
  helper.SilenceR();
  test::AmpMeshTripleHarness& h = *helper.h;
  std::optional<pp::amp::LinkDropReason> dropped;
  h.runtime_b->AddLinkEventListener([&](const pp::amp::LinkEvent& event) {
    if (event.kind == pp::amp::LinkEvent::Kind::Dropped && event.peer_id == h.peer_id_a) {
      dropped = event.reason;
    }
  });
  const int64_t asked_at = h.clock->NowMs();
  bool lossy = false;
  const common::Object answer = helper.Ask(Helper::FindPeerRequest(kNobody, common::Value(true)), 20'000, [&](size_t) {
    const int64_t into = h.clock->NowMs() - asked_at;
    const bool lose = into >= kHelpWalkDeadlineMs - 100 && into < kHelpWalkDeadlineMs + 400;
    if (lose != lossy) {
      lossy = lose;
      h.io_b->SetDropRate(lose ? 1.0 : 0.0);
    }
  });
  EXPECT_EQ(answer.getString("op").value_or(""), "find_peer_result") << common::DumpJson(answer);
  EXPECT_TRUE(answer.getIf<bool>("unfinished").value_or(false));
  EXPECT_FALSE(dropped.has_value()) << "the helper kept the asker's link: "
                                    << (dropped ? pp::amp::LinkDropReasonName(*dropped) : "");
  EXPECT_EQ(helper.b->Stats().help_deadline_answers, 1u);
}

// An asker steers which networks a helped walk dials, so those dials are paced per network (§ 6): R names twenty
// peers at its own address (each dial fails at once: the address answers as R). Past the pace a helped walk's ask
// fails sending nothing; the host's own lookup is not paced.
TEST(DhtHelpServerTest, AHelpedWalksDialsToOneNetworkArePaced) {
  Helper helper = Helper::Make(true, [](AmpDhtProtocolConfig& cfg) { cfg.tunables.find_peer_timeout_ms = 20'000; });
  test::AmpMeshTripleHarness& h = *helper.h;
  const std::vector<DhtCloserPeer> named = helper.NamedAtR(20);
  helper.RNames(named);

  const common::Object walked = helper.Ask(Helper::FindPeerRequest(kNobody, common::Value(true)), 20'000);
  EXPECT_EQ(walked.getString("op").value_or(""), "find_peer_result") << common::DumpJson(walked);
  const uint64_t paced = helper.b->Stats().help_dials_paced;
  EXPECT_EQ(paced, named.size() - kHelpDialsPerNetworkPerMinute) << "every name asked; past twelve, none dialled";
  EXPECT_EQ(helper.b->RoutingTable().CandidateCount(), 0u) << "a helped walk's hints are no candidates (§ 4.2a)";

  SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
  helper.b->FindPeer(kNobodyElse, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
  h.PumpUntil([&] { return wait.IsSettled(); }, 20'000);
  ASSERT_TRUE(wait.IsSettled());
  EXPECT_EQ(helper.b->Stats().help_dials_paced, paced) << "the host's own lookup dials as it always has";
  EXPECT_GT(helper.b->RoutingTable().CandidateCount(), 0u) << "the host's own lookup's hints are";

  // A minute on, the network's pace has room again (all twenty would be paced otherwise; R itself, its link gone
  // idle meanwhile, may be one of the twelve dials). A's link to B went idle too: it ends before A asks again, so the
  // ask dials afresh rather than open a channel on a link about to end.
  h.clock->Advance(60'000);
  h.PumpUntil([&] { return !h.runtime_a->IsConnected(h.peer_id_b); }, 200);
  const common::Object later = helper.Ask(Helper::FindPeerRequest(kNobodyElse, common::Value(true)), 20'000);
  EXPECT_EQ(later.getString("op").value_or(""), "find_peer_result") << common::DumpJson(later);
  const uint64_t paced_later = helper.b->Stats().help_dials_paced - paced;
  EXPECT_GE(paced_later, paced);
  EXPECT_LT(paced_later, named.size());
}

// After its deadline a walk settles (§ 8.2): the asker's next ask for the target waits for it rather than starting
// another, one more is answered `unfinished` at once, and the walk's end answers the one that waits.
TEST(DhtHelpServerTest, AWalkStillSettlingAnswersTheOneAskThatWaits) {
  Helper helper = Helper::Make(true, [](AmpDhtProtocolConfig& cfg) { cfg.tunables.find_peer_timeout_ms = 20'000; });
  test::AmpMeshTripleHarness& h = *helper.h;
  // R takes B's asks and answers them when told: that nobody has the target.
  struct Held {
    std::shared_ptr<pp::amp::ChannelSession> session;
    std::string req_id;
  };
  auto held = std::make_shared<std::vector<Held>>();
  pp::amp::ChannelPolicy holding =
      pp::amp::InboundReplyPolicy(pp::amp::ControlJsonChannelPolicy(std::chrono::seconds(30)));
  holding.keepalive = pp::amp::KeepaliveTier::Warm;
  h.runtime_r->SetProtocolHandler(
      kDhtProtocolId, [&h, held, holding](pp::amp::LinkHandle, const std::string& remote, const uint32_t channel_id) {
        auto slot = std::make_shared<size_t>(held->size());
        held->push_back({});
        (*held)[*slot].session =
            h.runtime_r->BindChannel(remote, channel_id, holding, [held, slot](Roe<std::vector<uint8_t>> frame) {
              if (frame) {
                const auto request = common::TryParseObject(std::string(frame->begin(), frame->end()));
                (*held)[*slot].req_id = request ? request->getString("req_id").value_or("") : "";
              }
              return true;
            });
      });
  helper.silent.push_back(nullptr); // the handler is cleared at the end
  const auto answer_held = [&] {
    for (const Held& ask : *held) {
      common::Object answer;
      answer.set("op", "find_peer_result");
      answer.set("req_id", ask.req_id);
      answer.set("version", int64_t{kDhtWireVersion});
      answer.set("peer_id", kNobody);
      answer.set("records", common::makeArray({}));
      answer.set("closer_peers", DhtCloserPeersToArray({}));
      answer.set("participant", true);
      const std::string body = common::DumpJson(answer);
      (void)ask.session->Send(std::vector<uint8_t>(body.begin(), body.end()));
    }
  };

  const common::Object first = helper.Ask(Helper::FindPeerRequest(kNobody, common::Value(true)), 20'000);
  EXPECT_TRUE(first.getIf<bool>("unfinished").value_or(false)) << common::DumpJson(first);
  ASSERT_FALSE(held->empty()) << "R took B's ask";

  common::Object busy;
  pp::amp::KeepaliveTier while_waiting = pp::amp::KeepaliveTier::None;
  bool answered_r = false;
  const common::Object waited = helper.Ask(Helper::FindPeerRequest(kNobody, common::Value(true)), 20'000, [&](size_t) {
    if (answered_r || helper.b->Stats().help_waited == 0) {
      return;
    }
    busy = helper.Ask(Helper::FindPeerRequest(kNobody, common::Value(true)));
    while_waiting = helper.TierToAsker();
    answer_held(); // the walk ends now
    answered_r = true;
  });
  EXPECT_TRUE(answered_r);
  EXPECT_TRUE(busy.getIf<bool>("unfinished").value_or(false)) << common::DumpJson(busy);
  EXPECT_FALSE(busy.getIf<bool>("walked").value_or(true));
  EXPECT_EQ(while_waiting, pp::amp::KeepaliveTier::Warm) << "the ask that waits holds its link";
  EXPECT_TRUE(waited.getIf<bool>("walked").value_or(false)) << common::DumpJson(waited);
  EXPECT_FALSE(waited.getIf<bool>("unfinished").has_value());
  const DhtOpsStats stats = helper.b->Stats();
  EXPECT_EQ(stats.help_waited, 1u);
  EXPECT_EQ(stats.help_busy, 1u);
  EXPECT_EQ(stats.help_walks_strangers, 1u) << "one walk answered all three";
  EXPECT_EQ(stats.help_in_flight, 0u);

  // The walk's miss is this asker's now: asked again, it is answered from it.
  const common::Object again = helper.FindPeer(kNobody, common::Value(true));
  EXPECT_TRUE(again.getIf<bool>("walked").value_or(false));
  EXPECT_EQ(helper.b->Stats().help_answered_held, 1u);
}

// A walk nobody answered is no walk: `walked` false, and nothing is kept for its asker (§ 8.2).
TEST(DhtHelpServerTest, AWalkNobodyAnsweredSaysItDidNotWalk) {
  Helper helper = Helper::Make(true);
  helper.h->runtime_r->RemoveProtocolHandler(kDhtProtocolId); // R refuses DHT asks now ("no handler")
  helper.h->runtime_r->SetRefuseUnhandledOpens(true);
  const common::Object answer = helper.FindPeer(kNobody, common::Value(true));
  EXPECT_EQ(answer.getString("op").value_or(""), "find_peer_result") << common::DumpJson(answer);
  EXPECT_FALSE(answer.getIf<bool>("walked").value_or(true));
  EXPECT_FALSE(answer.getIf<bool>("unfinished").has_value()) << "it ended";
  EXPECT_EQ(helper.b->Stats().help_walks_strangers, 1u);
  const common::Object again = helper.FindPeer(kNobody, common::Value(true));
  EXPECT_FALSE(again.getIf<bool>("walked").value_or(true));
  EXPECT_EQ(helper.b->Stats().help_answered_held, 0u) << "nothing was kept";
  EXPECT_EQ(helper.b->Stats().help_walks_strangers, 2u);
}

// An ask the helper refused itself (here: its dial cap leaves no room for yielding dials) is no fact about the peer:
// the walk did not walk, the peer keeps its place, and the host's own lookup dials it as always (§ 8.2).
TEST(DhtHelpServerTest, AWalkWhoseAsksWereRefusedHereSaysItDidNotWalk) {
  Helper helper = Helper::Make(true, {}, [](pp::amp::PeerLinkConfig& c) {
    c.max_concurrent_dials = pp::amp::kYieldingDialHeadroom; // no yielding dial ever starts
  });
  test::AmpMeshTripleHarness& h = *helper.h;
  (void)h.runtime_b->RequestDropLink(h.peer_id_r); // so asking R needs a dial
  h.PumpUntil([&] { return !h.runtime_b->IsConnected(h.peer_id_r); });
  ASSERT_FALSE(h.runtime_b->IsConnected(h.peer_id_r));
  const uint64_t r_asked = helper.r->Stats().inbound_find_peer;

  const common::Object answer = helper.FindPeer(kNobody, common::Value(true));
  EXPECT_EQ(answer.getString("op").value_or(""), "find_peer_result") << common::DumpJson(answer);
  EXPECT_FALSE(answer.getIf<bool>("walked").value_or(true)) << "nobody was asked";
  EXPECT_FALSE(answer.getIf<bool>("unfinished").has_value()) << "it ended";
  EXPECT_GE(helper.b->Stats().asks_refused_here, 1u);
  EXPECT_EQ(helper.r->Stats().inbound_find_peer, r_asked) << "nothing reached R";
  EXPECT_FALSE(h.runtime_b->IsConnected(h.peer_id_r));
  EXPECT_TRUE(helper.b->RoutingTable().Contains(h.peer_id_r)) << "R keeps its place";

  const uint64_t refused = helper.b->Stats().asks_refused_here;
  SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
  helper.b->FindPeer(kNobodyElse, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
  h.PumpUntil([&] { return wait.IsSettled(); }, 20'000);
  ASSERT_TRUE(wait.IsSettled());
  EXPECT_GT(helper.r->Stats().inbound_find_peer, r_asked) << "the host's own lookup dialled R";
  EXPECT_EQ(helper.b->Stats().asks_refused_here, refused);
}

// The host's own walk whose every ask this host refused itself (its one dial slot taken, and R needs a dial) sent
// nothing: it is no NobodyAnswered, which counts only asks that left this host (docs/DHT.md § 8.4).
TEST(DhtHelpServerTest, AnOwnWalkWhoseAsksWereAllRefusedHereIsNoNobodyAnswered) {
  Helper helper = Helper::Make(true, {}, [](pp::amp::PeerLinkConfig& c) { c.max_concurrent_dials = 1; });
  test::AmpMeshTripleHarness& h = *helper.h;
  (void)h.runtime_b->RequestDropLink(h.peer_id_r); // so asking R needs a dial
  h.PumpUntil([&] { return !h.runtime_b->IsConnected(h.peer_id_r); });
  ASSERT_FALSE(h.runtime_b->IsConnected(h.peer_id_r));
  // B's one dial slot: its own dial to an address nobody answers at.
  const auto nowhere = pp::amp::FormatAdpMultiaddr(pp::adp::IpEndpoint::V4(10, 0, 9, 9, 9), kNobodyElse);
  ASSERT_TRUE(static_cast<bool>(nowhere));
  ASSERT_TRUE(static_cast<bool>(h.runtime_b->RegisterEndpoint("nowhere", *nowhere)));
  h.runtime_b->EnsureAssociation("nowhere", [](pp::amp::LinkRoe) {});
  h.PumpAll();
  const uint64_t refused = helper.b->Stats().asks_refused_here;
  const uint64_t r_asked = helper.r->Stats().inbound_find_peer;

  SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
  helper.b->FindPeer(kNobody, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
  h.PumpUntil([&] { return wait.IsSettled(); }, 20'000);
  ASSERT_TRUE(wait.IsSettled());
  const AmpDhtProtocol::FindPeerRoe found =
      wait.Wait(std::chrono::milliseconds(0), AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::Generic, "unset"));
  ASSERT_FALSE(found);
  EXPECT_GT(helper.b->Stats().asks_refused_here, refused) << "R's ask was refused here";
  EXPECT_EQ(helper.r->Stats().inbound_find_peer, r_asked) << "nothing reached R";
  EXPECT_EQ(found.error().GetCode(), AmpDhtProtocol::Err::ConcurrencyLimit) << found.error().message;
}

// A walk that could not ask one of the closest it knew (refused here) has not looked there: no record is no miss.
// Answered not walked, and nothing kept for the asker (§ 8.2).
TEST(DhtHelpServerTest, AHelpedWalkThatSkippedOneOfTheClosestKeepsNoMiss) {
  Helper helper = Helper::Make(true, {}, [](pp::amp::PeerLinkConfig& c) {
    c.max_concurrent_dials = pp::amp::kYieldingDialHeadroom; // no yielding dial ever starts
  });
  test::AmpMeshTripleHarness& h = *helper.h;
  ASSERT_TRUE(h.runtime_b->IsConnected(h.peer_id_r)) << "R is asked over the link B has";
  helper.RNames(helper.NamedAtR(3)); // each needs a dial: refused here

  const common::Object answer = helper.FindPeer(kNobody, common::Value(true));
  EXPECT_EQ(answer.getString("op").value_or(""), "find_peer_result") << common::DumpJson(answer);
  EXPECT_FALSE(answer.getIf<bool>("walked").value_or(true)) << "R answered, but the walk did not look everywhere";
  EXPECT_EQ(helper.b->Stats().help_walks_not_looked, 1u);
  EXPECT_GE(helper.b->Stats().asks_refused_here, 1u);
  (void)helper.FindPeer(kNobody, common::Value(true));
  EXPECT_EQ(helper.b->Stats().help_answered_held, 0u) << "no miss was kept";
  EXPECT_EQ(helper.b->Stats().help_walks_strangers, 2u) << "it walked again";
}

// The host's own lookup: one of the closest refused here (its own dial cap full) keeps no 60 s miss either; once the
// cap has room the next lookup asks it (§ 4.4).
TEST(DhtHelpServerTest, AHostsOwnLookupThatSkippedOneOfTheClosestKeepsNoMiss) {
  Helper helper = Helper::Make(true, {}, [](pp::amp::PeerLinkConfig& c) { c.max_concurrent_dials = 1; });
  test::AmpMeshTripleHarness& h = *helper.h;
  ASSERT_TRUE(h.runtime_b->IsConnected(h.peer_id_r)) << "R answers over the link B has";
  helper.RNames(helper.NamedAtR(3)); // each needs a dial: refused here while the slot is taken
  // B's one dial slot: its own dial to an address nobody answers at.
  const auto nowhere = pp::amp::FormatAdpMultiaddr(pp::adp::IpEndpoint::V4(10, 0, 9, 9, 9), kNobodyElse);
  ASSERT_TRUE(static_cast<bool>(nowhere));
  ASSERT_TRUE(static_cast<bool>(h.runtime_b->RegisterEndpoint("nowhere", *nowhere)));
  std::optional<bool> nowhere_done;
  h.runtime_b->EnsureAssociation("nowhere", [&](pp::amp::LinkRoe r) { nowhere_done = static_cast<bool>(r); });
  h.PumpAll();
  const uint64_t r_asked = helper.r_named_answers->load();

  const auto find = [&] {
    SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
    helper.b->FindPeer(kNobody, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
    h.PumpUntil([&] { return wait.IsSettled(); }, 20'000);
    EXPECT_TRUE(wait.IsSettled());
  };
  find();
  EXPECT_GT(helper.r_named_answers->load(), r_asked) << "R answered";
  EXPECT_GE(helper.b->Stats().asks_refused_here, 1u) << "the peers R named were refused here";
  const uint64_t r_asked_once = helper.r_named_answers->load();
  h.PumpUntil([&] { return nowhere_done.has_value(); }, 20'000);
  ASSERT_TRUE(nowhere_done.has_value());
  find();
  EXPECT_GT(helper.r_named_answers->load(), r_asked_once) << "no miss was kept: the next lookup asked R";
}

// The hold goes with the ask, on every way out but the answer too (§ 8.2).
TEST(DhtHelpServerTest, AHelpedAsksLinkGoesBackWhenTheWalkAnswers) {
  Helper helper = Helper::Make(true);
  const common::Object walked = helper.FindPeer(helper.h->peer_id_r, common::Value(true));
  EXPECT_TRUE(walked.getIf<bool>("walked").value_or(false));
  helper.h->PumpUntil([&] { return helper.TierToAsker() == pp::amp::KeepaliveTier::None; }, 200);
  EXPECT_TRUE(helper.StaysCold(100));
}

TEST(DhtHelpServerTest, AHelpedAsksLinkGoesBackWhenTheAskerCloses) {
  Helper helper = Helper::Make(true, [](AmpDhtProtocolConfig& cfg) { cfg.tunables.find_peer_timeout_ms = 20'000; });
  helper.SilenceR();
  pp::amp::KeepaliveTier while_waiting = pp::amp::KeepaliveTier::None;
  const test::RawJsonReplies gave_up =
      helper.Exchange(Helper::FindPeerRequest(kNobody, common::Value(true)), 2000, [&](const size_t round) {
        if (round == 1500) {
          while_waiting = helper.TierToAsker();
        }
      }); // A stops waiting at 2 s and closes the channel
  EXPECT_TRUE(gave_up.frames.empty());
  EXPECT_EQ(while_waiting, pp::amp::KeepaliveTier::Warm);
  helper.h->PumpUntil([&] { return helper.TierToAsker() == pp::amp::KeepaliveTier::None; }, 200);
  EXPECT_TRUE(helper.StaysCold(200)) << "the asker closed: the walk runs on, the link is let go";
  helper.h->PumpUntil([&] { return helper.b->Stats().help_in_flight == 0; }, 8000);
  EXPECT_EQ(helper.b->Stats().help_in_flight, 0u) << "its deadline still ends it";
}

TEST(DhtHelpServerTest, StopClosesTheHelpedAsksAndLetsTheirLinksGo) {
  Helper helper = Helper::Make(true, [](AmpDhtProtocolConfig& cfg) { cfg.tunables.find_peer_timeout_ms = 20'000; });
  helper.SilenceR();
  pp::amp::KeepaliveTier before_stop = pp::amp::KeepaliveTier::None;
  int64_t stopped_at = 0;
  const test::RawJsonReplies stopped =
      helper.Exchange(Helper::FindPeerRequest(kNobody, common::Value(true)), 4000, [&](const size_t round) {
        if (round == 1500) {
          before_stop = helper.TierToAsker();
          helper.b->Stop();
          stopped_at = helper.h->clock->NowMs();
        }
      });
  EXPECT_EQ(before_stop, pp::amp::KeepaliveTier::Warm);
  EXPECT_TRUE(stopped.frames.empty());
  EXPECT_TRUE(stopped.closed) << "the asker is told: its channel ended";
  EXPECT_LT(helper.h->clock->NowMs() - stopped_at, 500) << "closed at Stop, not held until the deadline";
  helper.h->PumpUntil([&] { return helper.TierToAsker() == pp::amp::KeepaliveTier::None; }, 200);
  EXPECT_TRUE(helper.StaysCold(100));
}

// A refused ask holds nothing: the hold starts only for an ask the limits let in.
TEST(DhtHelpServerTest, ARefusedAskHoldsNoLink) {
  Helper helper = Helper::Make(true, [](AmpDhtProtocolConfig& cfg) { cfg.help_limits.asker_per_minute = 1; });
  EXPECT_TRUE(helper.FindPeer(kNobody, common::Value(true)).getIf<bool>("walked").value_or(false));
  helper.h->PumpUntil([&] { return helper.TierToAsker() == pp::amp::KeepaliveTier::None; }, 200);
  bool cold = true;
  const common::Object refused =
      helper.Ask(Helper::FindPeerRequest(kNobodyElse, common::Value(true)), 4000,
                 [&](size_t) { cold = cold && helper.TierToAsker() == pp::amp::KeepaliveTier::None; });
  EXPECT_EQ(refused.getString("code").value_or(""), "rate_limited");
  EXPECT_TRUE(cold);
  EXPECT_TRUE(helper.StaysCold(100));
}

// What an asker can make a helper dial it cannot make the helper keep (§ 8.2): R answers B's ask with a hint naming a
// peer B has no address for. B's helped walk dials it there and, when that ask ends, forgets the address. B's own
// lookup, given the same hint, dials it there too; nobody answers there, so it forgets it as well: an address nobody
// answered at is not left first for the host's other jobs (docs/DHT.md § 4.2).
TEST(DhtHelpServerTest, AHelpedWalkLeavesTheDialBookAsItFoundIt) {
  Helper helper = Helper::Make(true);
  test::AmpMeshTripleHarness& h = *helper.h;
  pp::adp::IpEndpoint nowhere = h.addr_r;
  nowhere.port = static_cast<uint16_t>(nowhere.port + 7);
  const auto hinted = pp::amp::FormatAdpMultiaddr(nowhere, kNobodyElse);
  ASSERT_TRUE(static_cast<bool>(hinted));
  std::vector<std::shared_ptr<pp::amp::ChannelSession>> sessions;
  h.runtime_r->SetProtocolHandler(kDhtProtocolId, [&](pp::amp::LinkHandle, const std::string& remote_peer_id,
                                                      const uint32_t channel_id) {
    auto holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
    *holder = h.runtime_r->BindChannel(
        remote_peer_id, channel_id, pp::amp::ControlJsonChannelPolicy(), [&, holder](Roe<std::vector<uint8_t>> frame) {
          if (!frame || !*holder) {
            return false;
          }
          const auto request = common::TryParseObject(std::string(frame->begin(), frame->end()));
          common::Object answer;
          answer.set("op", "find_peer_result");
          answer.set("req_id", request ? request->getString("req_id").value_or("") : "");
          answer.set("version", int64_t{kDhtWireVersion});
          answer.set("peer_id", request ? request->getString("peer_id").value_or("") : "");
          answer.set("records", common::makeArray({}));
          answer.set("closer_peers", DhtCloserPeersToArray({{kNobodyElse, *hinted}}));
          answer.set("participant", true);
          const std::string body = common::DumpJson(answer);
          (void)(*holder)->Send(std::vector<uint8_t>(body.begin(), body.end()));
          return true;
        });
    sessions.push_back(*holder);
  });
  helper.silent = sessions; // the handler is cleared at the end

  bool dialled = false; // B did take the hint: the test would pass with no dial at all otherwise
  const common::Object walked = helper.Ask(Helper::FindPeerRequest(kNobody, common::Value(true)), 20'000, [&](size_t) {
    dialled = dialled || h.runtime_b->GetLinkSnapshot(kNobodyElse).has_endpoint;
  });
  EXPECT_EQ(walked.getString("op").value_or(""), "find_peer_result") << common::DumpJson(walked);
  EXPECT_TRUE(dialled);
  helper.h->PumpUntil([&] { return !h.runtime_b->GetLinkSnapshot(kNobodyElse).has_endpoint; }, 20'000);
  EXPECT_FALSE(h.runtime_b->GetLinkSnapshot(kNobodyElse).has_endpoint) << "the hint's address was taken back";

  SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
  helper.b->FindPeer(kNobody, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
  bool own_dialled = false;
  helper.h->PumpUntil(
      [&] {
        own_dialled = own_dialled || h.runtime_b->GetLinkSnapshot(kNobodyElse).has_endpoint;
        return wait.IsSettled();
      },
      20'000);
  ASSERT_TRUE(wait.IsSettled());
  EXPECT_TRUE(own_dialled) << "the host's own lookup dialled the hint";
  EXPECT_FALSE(h.runtime_b->GetLinkSnapshot(kNobodyElse).has_endpoint)
      << "nobody answered there: the host's own lookup took it back too";
}

// A helped walk asks a peer B has no address for, at the address its table holds, and the peer answers there: the
// asker chose the target, so the book is put back, answered or not (docs/DHT.md § 8.2).
TEST(DhtHelpServerTest, AHelpedWalksAskAnsweredWhereTheTableHoldsThePeerPutsTheBookBack) {
  Helper helper = Helper::Make(true);
  test::AmpMeshTripleHarness& h = *helper.h;
  // R's record B holds names another address, so the record keeps nothing the ask books.
  auto elsewhere = pp::amp::FormatAdpMultiaddr(pp::adp::IpEndpoint::V4(10, 0, 0, 9, 2999), h.peer_id_r);
  ASSERT_TRUE(static_cast<bool>(elsewhere));
  helper.cfg_r.listen_multiaddrs = {*elsewhere};
  helper.r_publishes->store(true);
  helper.r->Configure(helper.cfg_r);
  const auto b_holds_elsewhere = [&] {
    const std::optional<PeerRoutingRecord> held = helper.b->LocalRecord(h.peer_id_r);
    return held && held->multiaddrs == std::vector<std::string>{*elsewhere};
  };
  for (int i = 0; i < 20 && !b_holds_elsewhere(); ++i) {
    h.runtime_r->IoExecutor()->RunAndWait([&] { helper.r->Tick(); });
    h.PumpUntil(b_holds_elsewhere, 500);
  }
  ASSERT_TRUE(b_holds_elsewhere());
  helper.r_publishes->store(false);
  helper.RNames({});                            // R answers: nobody closer
  h.runtime_b->UnregisterEndpoint(h.peer_id_r); // B keeps its link to R and no address for it
  ASSERT_FALSE(h.runtime_b->GetLinkSnapshot(h.peer_id_r).has_endpoint);
  const size_t r_answered = helper.r_named_answers->load();
  bool booked = false; // B did book R for the ask: the test would pass with no booking at all otherwise
  const common::Object walked = helper.Ask(Helper::FindPeerRequest(kNobody, common::Value(true)), 4000, [&](size_t) {
    booked = booked || !JobBookings::Of(*h.runtime_b)->BookedOn(h.peer_id_r).empty();
  });
  EXPECT_EQ(walked.getString("op").value_or(""), "find_peer_result") << common::DumpJson(walked);
  ASSERT_GT(helper.r_named_answers->load(), r_answered) << "B asked R, and R answered";
  EXPECT_TRUE(booked);
  helper.h->PumpUntil([&] { return !h.runtime_b->GetLinkSnapshot(h.peer_id_r).has_endpoint; }, 2'000);
  EXPECT_FALSE(h.runtime_b->GetLinkSnapshot(h.peer_id_r).has_endpoint) << "put back as the walk found it";
}

/** A peer nobody runs: its own record, signed with its key, naming one address where nobody answers. */
struct Absent {
  std::string peer_id;
  std::string address;
  crypto::MlDsaKeyPair keys;

  static Absent Make() {
    Absent out;
    auto keys = crypto::MlDsa::GenerateKeyPair();
    EXPECT_TRUE(static_cast<bool>(keys));
    out.keys = keys.valueOr(crypto::MlDsaKeyPair{});
    out.peer_id = pp::amp::PeerIdFromIdentityKey(out.keys.public_key);
    out.address = pp::amp::FormatAdpMultiaddr(pp::adp::IpEndpoint::V4(10, 0, 9, 9, 9), out.peer_id).valueOr("");
    EXPECT_FALSE(out.address.empty());
    return out;
  }

  PeerRoutingRecord Record(const int64_t seq) const {
    PeerRoutingRecord record;
    record.peer_id = peer_id;
    record.seq = seq;
    record.issued_at = util::NowUnixMs() / 1000;
    record.multiaddrs = {address};
    record.public_key_b64 = PeerRoutingPublicKeyB64(keys.public_key).valueOr("");
    auto signed_record = SignPeerRoutingRecord(std::move(record), keys.secret_key);
    EXPECT_TRUE(static_cast<bool>(signed_record));
    return signed_record.valueOr(PeerRoutingRecord{});
  }

  /** B's reach record holds it down at its address (wired, or with only the mark given when `wired` is off). */
  std::function<void(AmpDhtProtocolConfig&)> HeldDownOnB(const bool wired = true) const {
    return [id = peer_id, at = address, wired](AmpDhtProtocolConfig& cfg) {
      if (wired) {
        cfg.reach_held_down = [id](const std::string& peer_id) { return peer_id == id; };
      }
      cfg.reach_mark = [at](const std::string&) { return DhtReachMark{2, {at}}; };
    };
  }
};

/** B's own lookup of `target`, after a miss or not, settled. */
AmpDhtProtocol::FindPeerRoe OwnLookup(Helper& helper, const std::string& target, const bool after_miss) {
  SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
  auto done = [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); };
  if (after_miss) {
    helper.b->FindPeerAfterMiss(target, done);
  } else {
    helper.b->FindPeer(target, done);
  }
  helper.h->PumpUntil([&] { return wait.IsSettled(); }, 20'000);
  EXPECT_TRUE(wait.IsSettled());
  return wait.Wait(std::chrono::seconds(1), AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::Timeout, "unsettled"));
}

// The host's own walk asks a peer at a hint's address that a record it holds for the peer names, and nobody answers
// there: the address stays in the dial book, the subject's own word (docs/DHT.md § 4.2).
TEST(DhtHelpServerTest, AHintAHeldRecordNamesStaysThoughNobodyAnsweredThere) {
  const Absent x = Absent::Make();
  Helper helper = Helper::Make(true);
  helper.RNames({}, {x.Record(5)});
  ASSERT_TRUE(static_cast<bool>(OwnLookup(helper, x.peer_id, false))) << "B holds x's record";
  ASSERT_FALSE(helper.h->runtime_b->PreferredMultiaddr(x.peer_id).has_value());

  helper.RNames({{x.peer_id, x.address}});
  (void)OwnLookup(helper, kNobody, false); // x asked where R named it: nobody answers there
  EXPECT_EQ(helper.h->runtime_b->PreferredMultiaddr(x.peer_id).value_or(""), x.address);
}

// A held-down peer the host's own walk asks at an address the mark does not stand on is dialled there alone: the
// failed dial tries none of the peer's other addresses, a proved one included (docs/DHT.md § 4.2).
TEST(DhtHelpServerTest, AHeldDownPeerAskedElsewhereIsDialledThereAlone) {
  const Absent x = Absent::Make();
  Helper helper = Helper::Make(true, x.HeldDownOnB());
  pp::amp::AmpRuntime& b = *helper.h->runtime_b;
  ASSERT_TRUE(static_cast<bool>(b.RegisterEndpoint(x.peer_id, x.address))); // proved: the host's own word
  const std::string elsewhere =
      pp::amp::FormatAdpMultiaddr(pp::adp::IpEndpoint::V4(10, 0, 9, 8, 9), x.peer_id).valueOr("");
  helper.RNames({{x.peer_id, elsewhere}});
  std::vector<std::vector<std::string>> proved_tried; // each failed dial of x's
  (void)b.AddLinkEventListener([&](const pp::amp::LinkEvent& event) {
    if (event.kind == pp::amp::LinkEvent::Kind::DialFailed && event.dial_key == x.peer_id) {
      proved_tried.push_back(event.proved_addresses_tried);
    }
  });

  (void)OwnLookup(helper, kNobody, false);
  EXPECT_EQ(helper.b->Stats().reach_held_asked_elsewhere, 1u);
  ASSERT_FALSE(proved_tried.empty()) << "x was dialled where R named it";
  for (const std::vector<std::string>& tried : proved_tried) {
    EXPECT_TRUE(tried.empty()) << "a proved address was tried: " << tried.front();
  }
  EXPECT_EQ(b.PreferredMultiaddr(x.peer_id).value_or(""), x.address) << "put back";
}

// A record whose every way this host holds down does not end its own walk, which asks on to its end and keeps it
// (docs/DHT.md § 4.4). That walk was the one a lookup after a miss would run: the lookup after the dial to it misses
// answers at once, with no second walk.
TEST(DhtHelpServerTest, AWalkPastARecordWithNoWayHereRunsNoSecondWalkAfterTheMiss) {
  const Absent x = Absent::Make();
  Helper helper = Helper::Make(true, x.HeldDownOnB());
  helper.RNames({}, {x.Record(5)});
  const uint64_t issued = helper.b->Stats().find_peer_issued;

  const auto found = OwnLookup(helper, x.peer_id, false);
  ASSERT_TRUE(static_cast<bool>(found)) << found.error().message;
  EXPECT_EQ(found->record.seq, 5) << "kept, and answered: the newest record seen";
  EXPECT_EQ(helper.b->Stats().find_peer_issued, issued + 1);

  const auto after = OwnLookup(helper, x.peer_id, true);
  ASSERT_TRUE(static_cast<bool>(after)) << after.error().message;
  EXPECT_TRUE(after->nothing_newer);
  EXPECT_EQ(helper.b->Stats().find_peer_issued, issued + 1) << "one walk";
  EXPECT_EQ(helper.b->Stats().after_miss_lookups, 0u);
}

// With the reach record unwired nothing is held down: the record ends the walk as any does, and the lookup after a
// miss walks past it.
TEST(DhtHelpServerTest, WithTheReachRecordUnwiredARecordEndsTheWalkAsAnyDoes) {
  const Absent x = Absent::Make();
  Helper helper = Helper::Make(true, x.HeldDownOnB(/*wired=*/false));
  helper.RNames({}, {x.Record(5)});
  const uint64_t issued = helper.b->Stats().find_peer_issued;

  const auto found = OwnLookup(helper, x.peer_id, false);
  ASSERT_TRUE(static_cast<bool>(found)) << found.error().message;
  EXPECT_EQ(found->record.seq, 5);
  const auto after = OwnLookup(helper, x.peer_id, true);
  ASSERT_TRUE(static_cast<bool>(after)) << after.error().message;
  EXPECT_TRUE(after->nothing_newer);
  EXPECT_EQ(helper.b->Stats().after_miss_lookups, 1u) << "a lookup after a miss, walked";
  EXPECT_EQ(helper.b->Stats().find_peer_issued, issued + 2);
}

// A helped walk's record is for its asker, who dials it from its own place: the helper's marks say only that the
// helper cannot reach it. The walk ends on the first valid record, as any helped walk does (docs/DHT.md § 4.4).
TEST(DhtHelpServerTest, AHelpedWalkEndsOnTheFirstValidRecordWhateverTheHelperHoldsDown) {
  const Absent x = Absent::Make();
  Helper helper = Helper::Make(true, x.HeldDownOnB());
  helper.RNames(helper.NamedAtR(3), {x.Record(5)}); // and peers that would be asked next, if the walk went on
  const uint64_t asks = helper.b->Stats().help_asks;

  const common::Object walked = helper.FindPeer(x.peer_id, common::Value(true));
  EXPECT_EQ(RecordsIn(walked), 1u) << common::DumpJson(walked);
  EXPECT_TRUE(walked.getIf<bool>("walked").value_or(false));
  EXPECT_EQ(helper.b->Stats().help_asks, asks + 1) << "R alone: the walk ended on its record";
}

} // namespace
} // namespace pp::mesh
