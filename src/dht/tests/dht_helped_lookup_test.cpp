#include "mesh/dht/AmpDhtProtocol.h"
#include "mesh/dht/DhtRecordCodec.h"

#include "common/SettledWait.h"
#include "common/ValueJson.h"
#include "mesh/testing/mesh_triple_harness.h"

#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/InboundReply.h"

#include <gtest/gtest.h>

#include <atomic>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// A host that looks peers up only through helpers its consumer lists (docs/DHT.md § 8.4): A asks; B and R help, for
// real (B walks, R holds its own record) or by script (each answers what the test says).
namespace pp::mesh {
namespace {

const std::string kNobody = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";
const std::string kNobodyElse = "QmXoypizjW3WknFiJnKLwHCnL72vedxjQkDDP1mXWo6uco";

using FoundRoe = AmpDhtProtocol::FindPeerRoe;
using Err = AmpDhtProtocol::Err;

/** A helper that answers each ask as `answer` says: an answer to send at once, or none (held until `AnswerHeld`). */
struct ScriptedHelper {
  using Answer = std::function<std::optional<common::Object>(const common::Object& request, size_t nth)>;
  struct Held {
    std::shared_ptr<pp::amp::ChannelSession> session;
    std::string req_id;
    std::string target;
  };

  pp::amp::AmpRuntime* runtime = nullptr;
  /** Shared, so a test may change the script after Install. */
  std::shared_ptr<Answer> answer = std::make_shared<Answer>();
  std::shared_ptr<std::atomic<size_t>> asks = std::make_shared<std::atomic<size_t>>(0);
  std::shared_ptr<std::atomic<size_t>> walk_asks = std::make_shared<std::atomic<size_t>>(0);
  std::shared_ptr<std::atomic<size_t>> closed = std::make_shared<std::atomic<size_t>>(0);
  std::shared_ptr<std::vector<Held>> held = std::make_shared<std::vector<Held>>();
  std::shared_ptr<std::vector<std::shared_ptr<pp::amp::ChannelSession>>> sessions =
      std::make_shared<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>();

  void Install(pp::amp::AmpRuntime& on) {
    runtime = &on;
    // Its channels wait up to 30 s and hold no cadence of their own: the asker's end is what holds the link.
    const pp::amp::ChannelPolicy policy =
        pp::amp::InboundReplyPolicy(pp::amp::ControlJsonChannelPolicy(std::chrono::seconds(30)));
    on.SetProtocolHandler(kDhtProtocolId, [this, policy](pp::amp::LinkHandle, const std::string& remote,
                                                         const uint32_t channel_id) {
      auto holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
      *holder = runtime->BindChannel(
          remote, channel_id, policy,
          [holder, script = answer, asks = asks, walk_asks = walk_asks, held = held](Roe<std::vector<uint8_t>> frame) {
            if (!frame || !*holder) {
              return false;
            }
            const auto request = common::TryParseObject(std::string(frame->begin(), frame->end()));
            if (!request) {
              return false;
            }
            const size_t nth = asks->fetch_add(1);
            if (request->getIf<bool>("walk").value_or(false)) {
              walk_asks->fetch_add(1);
            }
            std::optional<common::Object> reply = (*script)(*request, nth);
            if (!reply) {
              held->push_back(
                  {*holder, request->getString("req_id").value_or(""), request->getString("peer_id").value_or("")});
              return true;
            }
            reply->set("req_id", request->getString("req_id").value_or(""));
            const std::string body = common::DumpJson(*reply);
            (void)(*holder)->Send(std::vector<uint8_t>(body.begin(), body.end()));
            return true;
          },
          [closed = closed](const auto&) { closed->fetch_add(1); });
      sessions->push_back(*holder);
    });
  }

  /** Answers the last held ask with `reply`. */
  void AnswerHeld(common::Object reply) {
    ASSERT_FALSE(held->empty());
    const Held last = held->back();
    held->pop_back();
    reply.set("req_id", last.req_id);
    const std::string body = common::DumpJson(reply);
    (void)last.session->Send(std::vector<uint8_t>(body.begin(), body.end()));
  }
};

common::Object Result(const std::string& target, std::optional<bool> walked, const bool unfinished = false) {
  common::Object answer;
  answer.set("op", "find_peer_result");
  answer.set("version", int64_t{kDhtWireVersion});
  answer.set("peer_id", target);
  answer.set("records", common::makeArray({}));
  answer.set("closer_peers", DhtCloserPeersToArray({}));
  answer.set("participant", true);
  answer.set("helps", true);
  if (walked) {
    answer.set("walked", *walked);
  }
  if (unfinished) {
    answer.set("unfinished", true);
  }
  return answer;
}

common::Object RateLimited(std::optional<common::Value> retry_after_ms) {
  common::Object refused;
  refused.set("op", "error");
  refused.set("version", int64_t{kDhtWireVersion});
  refused.set("code", "rate_limited");
  refused.set("message", "dht help limited");
  if (retry_after_ms) {
    refused.set("retry_after_ms", *retry_after_ms);
  }
  return refused;
}

/** A asks through helpers; B and R are scripted, or (Real) B helps and R holds its own record. */
struct Asker {
  std::unique_ptr<test::AmpMeshTripleHarness> h;
  std::unique_ptr<AmpDhtProtocol> a;
  std::unique_ptr<AmpDhtProtocol> b;
  std::unique_ptr<AmpDhtProtocol> r;
  ScriptedHelper scripted_b;
  ScriptedHelper scripted_r;

  static AmpDhtProtocolConfig ConfigFor(const std::string& peer_id, const std::string& ma,
                                        const pp::amp::MshIdentity& id, std::vector<std::string> query_peers) {
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = peer_id;
    cfg.listen_multiaddrs = {ma};
    cfg.device_signing_secret = id.ml_dsa_secret_key;
    cfg.device_signing_public = id.ml_dsa_public_key;
    cfg.query_peer_keys = std::move(query_peers);
    return cfg;
  }

  DhtClocks Clocks() const {
    return DhtClocks{.steady_ms = [clock = h->clock] { return clock->NowMs(); }};
  }

  /** A, a host that does not take part, looking up through `helpers` (B and R by name). */
  void StartAsker(const std::function<void(AmpDhtProtocolConfig&)>& tune) {
    EXPECT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_b, h->ma_b)));
    EXPECT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_r, h->ma_r)));
    a = std::make_unique<AmpDhtProtocol>(*h->runtime_a, AmpDhtProtocol::WorkerPost{}, Clocks());
    AmpDhtProtocolConfig cfg = ConfigFor(h->peer_id_a, h->ma_a, h->alice, {});
    cfg.lookup = DhtLookupMode::Helped;
    cfg.helpers = {h->peer_id_b, h->peer_id_r};
    if (tune) {
      tune(cfg);
    }
    a->Configure(cfg);
    a->Start();
  }

  static Asker Scripted(ScriptedHelper::Answer b, ScriptedHelper::Answer r,
                        const std::function<void(AmpDhtProtocolConfig&)>& tune = {}) {
    Asker out;
    auto created = test::AmpMeshTripleHarness::Create();
    EXPECT_TRUE(static_cast<bool>(created)) << created.error().message;
    out.h = std::move(*created);
    *out.scripted_b.answer = std::move(b);
    *out.scripted_r.answer = std::move(r);
    out.scripted_b.Install(*out.h->runtime_b);
    out.scripted_r.Install(*out.h->runtime_r);
    out.StartAsker(tune);
    return out;
  }

  /** B helps and has R in its table; R holds its own record, which only R serves. */
  static Asker Real(const std::function<void(AmpDhtProtocolConfig&)>& tune = {}) {
    Asker out;
    auto created = test::AmpMeshTripleHarness::Create();
    EXPECT_TRUE(static_cast<bool>(created)) << created.error().message;
    out.h = std::move(*created);
    test::AmpMeshTripleHarness& h = *out.h;
    EXPECT_TRUE(static_cast<bool>(h.runtime_b->RegisterEndpoint(h.peer_id_r, h.ma_r)));
    out.r = std::make_unique<AmpDhtProtocol>(*h.runtime_r, AmpDhtProtocol::WorkerPost{}, out.Clocks());
    out.b = std::make_unique<AmpDhtProtocol>(*h.runtime_b, AmpDhtProtocol::WorkerPost{}, out.Clocks());
    AmpDhtProtocolConfig cfg_r = ConfigFor(h.peer_id_r, h.ma_r, h.relay, {});
    cfg_r.participate = true;
    auto r_publishes = std::make_shared<std::atomic<bool>>(true);
    cfg_r.may_publish = [r_publishes] { return r_publishes->load(); };
    out.r->Configure(cfg_r);
    out.r->Start();
    AmpDhtProtocolConfig cfg_b = ConfigFor(h.peer_id_b, h.ma_b, h.bob, {h.peer_id_r});
    cfg_b.participate = true;
    cfg_b.help = true;
    out.b->Configure(cfg_b);
    out.b->Start();
    h.PumpUntil([&] { return out.b->RoutingTable().Contains(h.peer_id_r); }, 4000);
    EXPECT_TRUE(out.b->RoutingTable().Contains(h.peer_id_r));
    r_publishes->store(false);
    out.StartAsker([&](AmpDhtProtocolConfig& cfg) {
      cfg.helpers = {h.peer_id_b};
      if (tune) {
        tune(cfg);
      }
    });
    return out;
  }

  Asker() = default;
  Asker(Asker&&) = default;
  ~Asker() {
    if (h) {
      h->runtime_b->RemoveProtocolHandler(kDhtProtocolId);
      h->runtime_r->RemoveProtocolHandler(kDhtProtocolId);
    }
    for (AmpDhtProtocol* node : {a.get(), b.get(), r.get()}) {
      if (node) {
        node->Stop();
      }
    }
  }

  FoundRoe Find(const std::string& target, const size_t max_rounds = 30'000,
                const std::function<void(int64_t)>& each_round = {}, const bool after_miss = false) {
    SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
    const int64_t start = h->clock->NowMs();
    auto done = [&wait](FoundRoe found) { wait.Finish(std::move(found)); };
    if (after_miss) {
      a->FindPeerAfterMiss(target, done);
    } else {
      a->FindPeer(target, done);
    }
    for (size_t i = 0; i < max_rounds && !wait.IsSettled(); ++i) {
      h->PumpAll();
      if (each_round) {
        each_round(h->clock->NowMs() - start);
      }
    }
    EXPECT_TRUE(wait.IsSettled());
    if (!wait.IsSettled()) {
      return FoundRoe::error(AmpDhtProtocol::Failure::Of(Err::Generic, "test: never answered"));
    }
    return wait.Wait(std::chrono::milliseconds(0), AmpDhtProtocol::Failure::Of(Err::Generic, "test: never answered"));
  }

  /** Lets `ms` pass, then pumps until the links that went quiet meanwhile are seen gone. */
  void Wait(const int64_t ms) {
    h->clock->Advance(ms);
    for (int i = 0; i < 2000; ++i) {
      h->PumpAll();
    }
  }

  size_t AsksB() const { return scripted_b.asks->load(); }
  size_t AsksR() const { return scripted_r.asks->load(); }
};

Err CodeOf(const FoundRoe& found) {
  return found ? Err::Ok : found.error().GetCode();
}

TEST(DhtHelpedLookupTest, AHelperFindsTheRecordAndTheResultNamesIt) {
  Asker asker = Asker::Real();
  test::AmpMeshTripleHarness& h = *asker.h;
  EXPECT_EQ(asker.a->Lookup(), DhtLookupMode::Helped);

  const FoundRoe found = asker.Find(h.peer_id_r);
  ASSERT_TRUE(found) << found.error().message;
  EXPECT_EQ(found.value().record.peer_id, h.peer_id_r);
  EXPECT_EQ(found.value().helper, h.peer_id_b);
  EXPECT_FALSE(found.value().from_cache);
  EXPECT_EQ(asker.a->Stats().helped_asks, 1u);
  EXPECT_EQ(asker.b->Stats().help_walks_strangers, 1u);

  // Held now: answered at once, naming no helper.
  const FoundRoe held = asker.Find(h.peer_id_r);
  ASSERT_TRUE(held);
  EXPECT_TRUE(held.value().from_cache);
  EXPECT_TRUE(held.value().helper.empty());
  EXPECT_EQ(asker.a->Stats().helped_asks, 1u);
}

// After a miss (§ 4.4), a helper's record no newer than the one held is passed over: B answers A from memory with what
// it found for A a moment ago, and A's lookup ends with the held one, saying nothing newer was found.
TEST(DhtHelpedLookupTest, AfterAMissAHelpersRecordAtTheFloorIsPassedOver) {
  Asker asker = Asker::Real();
  test::AmpMeshTripleHarness& h = *asker.h;
  const FoundRoe found = asker.Find(h.peer_id_r);
  ASSERT_TRUE(found) << found.error().message;
  const int64_t held_seq = found.value().record.seq;

  const FoundRoe after = asker.Find(h.peer_id_r, 30'000, {}, /*after_miss=*/true);
  ASSERT_TRUE(after) << after.error().message;
  EXPECT_TRUE(after.value().nothing_newer);
  EXPECT_EQ(after.value().record.seq, held_seq);
  EXPECT_EQ(asker.a->Stats().helped_asks, 2u) << "B was asked again";
  EXPECT_EQ(asker.b->Stats().help_answered_held, 1u) << "and answered from memory, at the floor";
  EXPECT_EQ(asker.a->Stats().after_miss_lookups, 1u);
  EXPECT_EQ(asker.a->Stats().after_miss_nothing_newer, 1u);

  // Nothing newer is no miss: the held record still answers a plain lookup, at once.
  const FoundRoe plain = asker.Find(h.peer_id_r);
  ASSERT_TRUE(plain);
  EXPECT_TRUE(plain.value().from_cache);
  EXPECT_EQ(asker.a->Stats().helped_asks, 2u);
}

// A helper that answered without a word on the target (it did not walk, or its walk had not ended) settles nothing:
// a lookup after a miss that ends so does not spend the minute, and the next one inside it asks again (DHT.md § 4.4).
TEST(DhtHelpedLookupTest, AfterAMissAHelperWithNoWordLeavesTheMinutesTurn) {
  Asker asker = Asker::Real();
  test::AmpMeshTripleHarness& h = *asker.h;
  const FoundRoe found = asker.Find(h.peer_id_r);
  ASSERT_TRUE(found) << found.error().message;
  asker.Wait(DhtClient::kNotFoundCacheMs + 1000); // B no longer answers A from memory

  h.io_r->SetDropRate(1.0); // R gone: B has no word on it, and A's ask to R goes unanswered
  const uint64_t asks_before = asker.a->Stats().helped_asks;
  const FoundRoe first = asker.Find(h.peer_id_r, 30'000, {}, /*after_miss=*/true);
  ASSERT_FALSE(first);
  EXPECT_NE(CodeOf(first), Err::NotFound) << first.error().message;
  EXPECT_GT(asker.a->Stats().helped_asks, asks_before) << "a helper answered";
  EXPECT_EQ(asker.a->Stats().after_miss_lookups, 1u);
  const uint64_t asks = asker.a->Stats().helped_asks;

  (void)asker.Find(h.peer_id_r, 30'000, {}, /*after_miss=*/true);
  EXPECT_EQ(asker.a->Stats().after_miss_lookups, 2u) << "inside the minute, and it asked again";
  EXPECT_GT(asker.a->Stats().helped_asks, asks);
  EXPECT_EQ(asker.a->Stats().after_miss_nothing_newer, 0u);
}

TEST(DhtHelpedLookupTest, AHelpedMissIsKeptAsAnyMissIs) {
  Asker asker = Asker::Real();
  EXPECT_EQ(CodeOf(asker.Find(kNobody)), Err::NotFound);
  EXPECT_EQ(asker.a->Stats().helped_asks, 1u);
  EXPECT_EQ(CodeOf(asker.Find(kNobody)), Err::NotFound);
  EXPECT_EQ(asker.a->Stats().helped_asks, 1u) << "the miss is kept 60 s: no new ask";
  asker.Wait(DhtClient::kNotFoundCacheMs);
  EXPECT_EQ(CodeOf(asker.Find(kNobody)), Err::NotFound);
  EXPECT_EQ(asker.a->Stats().helped_asks, 2u);
}

TEST(DhtHelpedLookupTest, AHelpedLookupNeverAsksTheQueryPeers) {
  Asker asker = Asker::Scripted([](const common::Object&, size_t) { return std::nullopt; },
                                [](const common::Object&, size_t) { return std::nullopt; },
                                [](AmpDhtProtocolConfig& cfg) {
                                  cfg.query_peer_keys = cfg.helpers; // B and R as query peers, and as helpers none
                                  cfg.helpers = {};
                                });
  const FoundRoe found = asker.Find(kNobody);
  EXPECT_EQ(CodeOf(found), Err::NoHelpers);
  EXPECT_EQ(asker.AsksB() + asker.AsksR(), 0u);
  // No miss is kept: asked again, it fails the same way, not NotFound.
  EXPECT_EQ(CodeOf(asker.Find(kNobody)), Err::NoHelpers);
}

TEST(DhtHelpedLookupTest, AnUnfinishedAnswerIsAskedAgainOnceBeforeTheNextHelper) {
  const auto unfinished_then_walked = [](const common::Object& request, const size_t nth) {
    const std::string target = request.getString("peer_id").value_or("");
    return nth == 0 ? Result(target, false, true) : Result(target, true);
  };
  const auto always_unfinished = [](const common::Object& request, size_t) {
    return std::optional<common::Object>(Result(request.getString("peer_id").value_or(""), false, true));
  };
  Asker asker = Asker::Scripted(always_unfinished, unfinished_then_walked);
  EXPECT_EQ(CodeOf(asker.Find(kNobody)), Err::NotFound);
  EXPECT_EQ(asker.AsksB(), 2u) << "B: asked, unfinished, asked once more, unfinished again: passed on";
  EXPECT_EQ(asker.AsksR(), 2u) << "R: unfinished, then walked";
  EXPECT_EQ(asker.scripted_b.walk_asks->load(), 2u);
  EXPECT_EQ(asker.a->Stats().helped_asks, 4u);
  EXPECT_EQ(CodeOf(asker.Find(kNobody)), Err::NotFound);
  EXPECT_EQ(asker.AsksB() + asker.AsksR(), 4u) << "an unfinished answer was never kept; the walked one is";
}

// Helpers that only ever answer "unfinished" replied: the lookup that ends with them is no NobodyAnswered (§ 8.4).
TEST(DhtHelpedLookupTest, ALookupWhoseHelpersOnlyAnsweredUnfinishedIsNoNobodyAnswered) {
  const auto always_unfinished = [](const common::Object& request, size_t) {
    return std::optional<common::Object>(Result(request.getString("peer_id").value_or(""), false, true));
  };
  Asker asker = Asker::Scripted(always_unfinished, always_unfinished);
  const FoundRoe found = asker.Find(kNobody);
  EXPECT_NE(CodeOf(found), Err::Ok);
  EXPECT_NE(CodeOf(found), Err::NotFound) << "no helper walked: no miss";
  EXPECT_NE(CodeOf(found), Err::NobodyAnswered) << (found ? "" : found.error().message);
  EXPECT_EQ(asker.AsksB(), 2u);
  EXPECT_EQ(asker.AsksR(), 2u);
}

// Helpers that refused the ask at its open (they serve no DHT) answered: the lookup is no NobodyAnswered (§ 8.4).
TEST(DhtHelpedLookupTest, ALookupWhoseHelpersServeNoDhtFailsNotServed) {
  const auto unused = [](const common::Object&, size_t) -> std::optional<common::Object> { return std::nullopt; };
  Asker asker = Asker::Scripted(unused, unused);
  for (pp::amp::AmpRuntime* helper : {asker.h->runtime_b, asker.h->runtime_r}) {
    helper->RemoveProtocolHandler(kDhtProtocolId);
    helper->SetRefuseUnhandledOpens(true); // as a product host does: no handler, OpenAck "no handler"
  }
  const FoundRoe found = asker.Find(kNobody);
  EXPECT_EQ(CodeOf(found), Err::NotServed) << (found ? "" : found.error().message);
}

// A helper under its not-served hold is skipped, not asked: it gives no word in this lookup, and with the other helper
// silent, nobody answered (§ 8.4).
TEST(DhtHelpedLookupTest, AHelperHeldAsServingNoDhtIsNoReplyInTheNextLookup) {
  const auto unused = [](const common::Object&, size_t) -> std::optional<common::Object> { return std::nullopt; };
  Asker asker = Asker::Scripted(unused, unused);
  for (pp::amp::AmpRuntime* helper : {asker.h->runtime_b, asker.h->runtime_r}) {
    helper->RemoveProtocolHandler(kDhtProtocolId);
    helper->SetRefuseUnhandledOpens(true);
  }
  ASSERT_EQ(CodeOf(asker.Find(kNobody)), Err::NotServed) << "both said so: both held";
  asker.a->ForgetNotServed(asker.h->peer_id_b); // B's row changed; B is silent now
  asker.h->io_b->SetDropRate(1.0);
  const FoundRoe found = asker.Find(kNobody, 40'000);
  EXPECT_EQ(CodeOf(found), Err::NobodyAnswered) << (found ? "" : found.error().message);
}

TEST(DhtHelpedLookupTest, AHelperThatDidNotWalkPassesTheLookupOnAndNoMissIsKept) {
  // An older server's answer (no `walked`, hints), and fields of the wrong type, read as no walk (§ 8.1).
  const auto older = [](const common::Object& request, size_t) {
    return std::optional<common::Object>(Result(request.getString("peer_id").value_or(""), std::nullopt));
  };
  const auto odd = [](const common::Object& request, size_t) {
    common::Object answer = Result(request.getString("peer_id").value_or(""), std::nullopt);
    answer.set("walked", "true");
    answer.set("unfinished", int64_t{1});
    return std::optional<common::Object>(answer);
  };
  Asker asker = Asker::Scripted(older, odd);
  const FoundRoe found = asker.Find(kNobody);
  EXPECT_NE(CodeOf(found), Err::NotFound);
  EXPECT_NE(CodeOf(found), Err::Ok);
  EXPECT_NE(CodeOf(found), Err::NobodyAnswered) << "a helper's reply, whatever it says, is an answer";
  EXPECT_EQ(asker.AsksB(), 1u);
  EXPECT_EQ(asker.AsksR(), 1u) << "a wrong-typed `unfinished` is no reason to ask again";
  (void)asker.Find(kNobody);
  EXPECT_EQ(asker.AsksB() + asker.AsksR(), 4u) << "no miss was kept: asked again";
}

TEST(DhtHelpedLookupTest, ABadRecordFromAHelperPassesTheLookupOn) {
  const auto bad = [](const common::Object& request, size_t) {
    common::Object answer = Result(request.getString("peer_id").value_or(""), true);
    common::Object junk; // a version this build reads, and addresses of the wrong type: malformed
    junk.set("version", int64_t{kPeerRoutingRecordVersion});
    junk.set("peer_id", request.getString("peer_id").value_or(""));
    junk.set("multiaddrs", "not-a-list");
    answer.set("records", common::makeArray({common::Value(std::make_shared<common::Object>(junk))}));
    return std::optional<common::Object>(answer);
  };
  const auto walked = [](const common::Object& request, size_t) {
    return std::optional<common::Object>(Result(request.getString("peer_id").value_or(""), true));
  };
  Asker asker = Asker::Scripted(bad, walked);
  EXPECT_EQ(CodeOf(asker.Find(kNobody)), Err::NotFound);
  EXPECT_EQ(asker.AsksB(), 1u);
  EXPECT_EQ(asker.AsksR(), 1u) << "B's word with a bad record is no miss: R is asked";
}

/** B refuses with `retry_after_ms` as given; it is the only helper listed. */
struct HeldCase {
  std::optional<common::Value> given;
  int64_t held_ms;
};

TEST(DhtHelpedLookupTest, AHelperThatAnsweredRateLimitedIsHeldForItsRetryAfterWithinTheBounds) {
  const std::vector<HeldCase> cases = {
      {common::Value(int64_t{0}), kRetryAfterLeastMs},
      {common::Value(int64_t{-5}), kRetryAfterLeastMs},
      {common::Value(int64_t{2500}), 2500},
      {common::Value(std::numeric_limits<int64_t>::max()), kRetryAfterMostMs},
      {common::Value(std::string("1000")), kRetryAfterAbsentMs},
      {common::Value(2.5), kRetryAfterAbsentMs},
      {std::nullopt, kRetryAfterAbsentMs},
  };
  for (const HeldCase& c : cases) {
    SCOPED_TRACE(c.given ? common::DumpJson(*c.given) : std::string("absent"));
    Asker asker = Asker::Scripted([given = c.given](const common::Object&, size_t) { return RateLimited(given); },
                                  [](const common::Object&, size_t) { return std::nullopt; },
                                  [](AmpDhtProtocolConfig& cfg) { cfg.helpers.resize(1); });
    const FoundRoe refused = asker.Find(kNobody);
    EXPECT_EQ(CodeOf(refused), Err::ProtocolError) << (refused ? "" : refused.error().message);
    EXPECT_EQ(asker.AsksB(), 1u);
    EXPECT_EQ(asker.a->Stats().helpers_held, 1u);
    // Held: skipped unasked, and with nobody else to ask the lookup has no helper. No miss either way.
    EXPECT_EQ(CodeOf(asker.Find(kNobodyElse)), Err::NoHelpers);
    EXPECT_EQ(asker.AsksB(), 1u);
    // The hold began when B's refusal arrived, at most a few rounds (1 ms each) before the lookup above ended.
    asker.h->clock->Advance(c.held_ms - 20);
    EXPECT_EQ(CodeOf(asker.Find(kNobody, 5)), Err::NoHelpers) << "still held just before its end";
    asker.h->clock->Advance(20);
    (void)asker.Find(kNobody);
    EXPECT_EQ(asker.AsksB(), 2u) << "asked again once the hold ended";
  }
}

// Nothing reaches a helper listed with no address known, so it is skipped and not counted; the cap of three is counted
// in helpers reached (DhtHelpersTest covers it: three helpers reachable are more than this harness has).
TEST(DhtHelpedLookupTest, AHelperWithNoAddressKnownIsSkippedAndNotCounted) {
  Asker asker = Asker::Scripted(
      [](const common::Object& request, size_t) {
        return std::optional<common::Object>(Result(request.getString("peer_id").value_or(""), true));
      },
      [](const common::Object&, size_t) { return std::nullopt; },
      [](AmpDhtProtocolConfig& cfg) {
        cfg.helpers = {"QmUnknownHelperOne", "QmUnknownHelperTwo", "QmUnknownHelperThree", cfg.helpers.front()};
      });
  EXPECT_EQ(CodeOf(asker.Find(kNobody)), Err::NotFound);
  EXPECT_EQ(asker.AsksB(), 1u) << "B, fourth, is the first reached";
  EXPECT_EQ(asker.a->Stats().helped_asks, 1u);
}

/**
 * As a helper's deadline answers: B holds the first ask and answers it `unfinished` at 8 s (its walk's deadline), then
 * holds the ask again past A's 10 s; R is asked at about 18 s and holds. `answer_r_at`: R answers then (walked).
 */
FoundRoe FindPastBDeadline(Asker& asker, const std::optional<int64_t> answer_r_at, int64_t& took) {
  bool b_answered = false;
  bool r_answered = false;
  const int64_t start = asker.h->clock->NowMs();
  FoundRoe found = asker.Find(kNobody, 40'000, [&](const int64_t elapsed) {
    if (!b_answered && elapsed >= kHelpWalkDeadlineMs && !asker.scripted_b.held->empty()) {
      b_answered = true;
      asker.scripted_b.AnswerHeld(Result(kNobody, false, true));
    }
    if (answer_r_at && !r_answered && elapsed >= *answer_r_at && !asker.scripted_r.held->empty()) {
      r_answered = true;
      asker.scripted_r.AnswerHeld(Result(kNobody, true));
    }
  });
  took = asker.h->clock->NowMs() - start;
  EXPECT_TRUE(b_answered);
  EXPECT_EQ(r_answered, answer_r_at.has_value());
  return found;
}

const auto kHold = [](const common::Object&, size_t) -> std::optional<common::Object> { return std::nullopt; };

// The lookup ends at its budget, lets go of R's ask (its channel closes, so a helper's slot frees), and keeps no miss.
TEST(DhtHelpedLookupTest, AHelpedLookupEndsAtItsBudgetAndLetsGoOfTheAskInFlight) {
  Asker asker = Asker::Scripted(kHold, kHold);
  int64_t took = 0;
  const FoundRoe found = FindPastBDeadline(asker, std::nullopt, took);
  EXPECT_EQ(CodeOf(found), Err::Timeout);
  EXPECT_GE(took, kHelpedLookupBudgetMs);
  EXPECT_LE(took, kHelpedLookupBudgetMs + 50);
  EXPECT_EQ(asker.AsksB(), 2u);
  EXPECT_EQ(asker.AsksR(), 1u);
  EXPECT_EQ(asker.a->Stats().helped_lookups_out_of_time, 1u);
  asker.h->PumpUntil([&] { return asker.scripted_r.closed->load() > 0; }, 200);
  EXPECT_EQ(asker.scripted_r.closed->load(), 1u) << "the ask in flight was let go: its channel closed";
  // No miss was kept: the next lookup asks again.
  const auto walked = [](const common::Object& request, size_t) {
    return std::optional<common::Object>(Result(request.getString("peer_id").value_or(""), true));
  };
  *asker.scripted_b.answer = walked;
  *asker.scripted_r.answer = walked;
  EXPECT_EQ(CodeOf(asker.Find(kNobody, 2000)), Err::NotFound);
  EXPECT_EQ(asker.AsksB() + asker.AsksR(), 4u);
}

TEST(DhtHelpedLookupTest, AnAnswerJustBeforeTheBudgetEndsTheLookup) {
  Asker asker = Asker::Scripted(kHold, kHold);
  int64_t took = 0;
  const FoundRoe found = FindPastBDeadline(asker, kHelpedLookupBudgetMs - 100, took);
  EXPECT_EQ(CodeOf(found), Err::NotFound);
  EXPECT_LT(took, kHelpedLookupBudgetMs);
  EXPECT_EQ(asker.a->Stats().helped_lookups_out_of_time, 0u);
}

TEST(DhtHelpedLookupTest, ByTargetMovesATargetsNextLookupOnAfterAMiss) {
  const auto walked = [](const common::Object& request, size_t) {
    return std::optional<common::Object>(Result(request.getString("peer_id").value_or(""), true));
  };
  Asker asker = Asker::Scripted(walked, walked, [](AmpDhtProtocolConfig& cfg) {
    cfg.helper_order = DhtHelperOrder::ByTarget;
    cfg.helper_order_secret = std::vector<uint8_t>(32, 3);
  });
  EXPECT_EQ(asker.a->HelperOrder(), DhtHelperOrder::ByTarget);
  EXPECT_EQ(CodeOf(asker.Find(kNobody)), Err::NotFound);
  const bool b_first = asker.AsksB() == 1;
  EXPECT_EQ(asker.AsksB() + asker.AsksR(), 1u);
  asker.Wait(DhtClient::kNotFoundCacheMs);
  EXPECT_EQ(CodeOf(asker.Find(kNobody)), Err::NotFound);
  EXPECT_EQ(asker.AsksB(), 1u) << "each helper asked once: the second lookup went to the other";
  EXPECT_EQ(asker.AsksR(), 1u);
  // Another target keeps its own order: a lookup of it asks its first, whichever that is, and once.
  EXPECT_EQ(CodeOf(asker.Find(kNobodyElse)), Err::NotFound);
  EXPECT_EQ(asker.AsksB() + asker.AsksR(), 3u);
  (void)b_first;
}

// Nothing crosses the link while the helper walks: the asker's own end holds it warm (§ 8.4), not leaning on the
// helper's. B holds the ask and keeps no cadence; the ask ends at its 10 s timeout, over a link still up.
TEST(DhtHelpedLookupTest, TheAskersEndHoldsTheLinkWhileTheHelperWalks) {
  Asker asker = Asker::Scripted([](const common::Object&, size_t) { return std::nullopt; },
                                [](const common::Object&, size_t) { return std::nullopt; },
                                [](AmpDhtProtocolConfig& cfg) { cfg.helpers.resize(1); });
  pp::amp::KeepaliveTier at_six_seconds = pp::amp::KeepaliveTier::None;
  bool up_at_six_seconds = false;
  bool seen = false;
  const int64_t start = asker.h->clock->NowMs();
  const FoundRoe found = asker.Find(kNobody, 30'000, [&](const int64_t elapsed) {
    if (!seen && elapsed >= 6000) {
      seen = true;
      at_six_seconds = asker.h->runtime_a->SnapshotByPeerId(asker.h->peer_id_b).keepalive_tier;
      up_at_six_seconds = asker.h->runtime_a->IsConnected(asker.h->peer_id_b);
    }
  });
  EXPECT_NE(CodeOf(found), Err::Ok);
  EXPECT_GE(asker.h->clock->NowMs() - start, kHelpedAskTimeoutMs) << "the ask waited out its own timeout";
  EXPECT_EQ(at_six_seconds, pp::amp::KeepaliveTier::Warm);
  EXPECT_TRUE(up_at_six_seconds);
  asker.h->PumpAll();
  EXPECT_EQ(asker.h->runtime_a->SnapshotByPeerId(asker.h->peer_id_b).keepalive_tier, pp::amp::KeepaliveTier::None)
      << "the ask ended: its hold went";
}

/**
 * R, first in the order, answers `unfinished` just before its ask's 10 s, is asked again, and answers just before that
 * one's end that it did not walk: the lookup moves on to B, which A has no link to yet, about 4 s before its budget
 * ends. From then B is not pumped, so A's dial waits. `open_pending`: 200 ms before the budget B is let through until
 * A's link to it is up (B first in each round, so the open A then sends waits for the next), then silent again: only
 * the open waits at the budget (an open unanswered for some seconds would take the link down). Once the lookup has
 * ended, all are pumped for 2 s (within the open's own deadline).
 */
FoundRoe FindWhileBIsSilentAtTheBudget(Asker& asker, const bool open_pending) {
  test::AmpMeshTripleHarness& h = *asker.h;
  SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
  const int64_t start = h.clock->NowMs();
  asker.a->FindPeer(kNobody, [&wait](FoundRoe found) { wait.Finish(std::move(found)); });
  bool unfinished = false;
  bool passed_on = false;
  bool linked_before = false;
  for (size_t i = 0; i < 40'000 && !wait.IsSettled(); ++i) {
    const int64_t elapsed = h.clock->NowMs() - start;
    if (!unfinished && elapsed >= kHelpedAskTimeoutMs - 100 && !asker.scripted_r.held->empty()) {
      unfinished = true;
      asker.scripted_r.AnswerHeld(Result(kNobody, false, true));
    } else if (unfinished && !passed_on && elapsed >= 2 * kHelpedAskTimeoutMs - 300 &&
               !asker.scripted_r.held->empty()) {
      passed_on = true;
      asker.scripted_r.AnswerHeld(Result(kNobody, false));
    }
    if (!passed_on) {
      h.PumpAll();
      continue;
    }
    const bool let_b_through = open_pending && !linked_before && elapsed >= kHelpedLookupBudgetMs - 200;
    h.clock->Advance(1);
    if (let_b_through) {
      h.runtime_b->Pump();
      h.runtime_b->Tick();
    }
    h.runtime_r->Pump();
    h.runtime_a->Pump();
    h.runtime_r->Tick();
    h.runtime_a->Tick();
    if (let_b_through && h.runtime_a->IsConnected(h.peer_id_b)) {
      linked_before = true;
    }
  }
  EXPECT_TRUE(passed_on);
  EXPECT_EQ(linked_before, open_pending);
  EXPECT_TRUE(wait.IsSettled());
  for (int i = 0; i < 2000; ++i) {
    h.PumpAll();
  }
  return wait.Wait(std::chrono::milliseconds(0), AmpDhtProtocol::Failure::Of(Err::Generic, "test: never answered"));
}

void RAndThenB(AmpDhtProtocolConfig& cfg) {
  cfg.helpers = {cfg.helpers.at(1), cfg.helpers.at(0)};
}

// No helper replied before the budget: B and R hold their asks past A's 10 s each, and a third helper, listed at an
// address where nothing answers, is still being dialled when the budget comes (24 s). Nobody answered, this host's
// own count (docs/DHT.md § 8.4), and the dial in flight is let go.
TEST(DhtHelpedLookupTest, ALookupNoHelperRepliedToBeforeItsBudgetFailsNobodyAnswered) {
  Asker asker = Asker::Scripted(kHold, kHold, [](AmpDhtProtocolConfig& cfg) { cfg.helpers.push_back(kNobodyElse); });
  pp::adp::IpEndpoint nowhere = asker.h->addr_b;
  nowhere.port = static_cast<uint16_t>(nowhere.port + 1000);
  const auto at = pp::amp::FormatAdpMultiaddr(nowhere, kNobodyElse);
  ASSERT_TRUE(at);
  ASSERT_TRUE(static_cast<bool>(asker.h->runtime_a->RegisterEndpoint(kNobodyElse, *at)));
  const FoundRoe found = asker.Find(kNobody, 40'000);
  EXPECT_EQ(CodeOf(found), Err::NobodyAnswered) << (found ? "" : found.error().message);
  EXPECT_EQ(asker.AsksB(), 1u);
  EXPECT_EQ(asker.AsksR(), 1u);
  EXPECT_EQ(asker.a->Stats().helped_lookups_out_of_time, 1u) << "it ended at its budget";
}

// The one helper listed is gone (nothing reaches it): its ask fails before the budget, nobody else is left to ask, and
// the lookup fails NobodyAnswered then, not at the budget.
TEST(DhtHelpedLookupTest, ALookupWhoseOnlyHelperIsGoneFailsNobodyAnsweredBeforeItsBudget) {
  Asker asker = Asker::Scripted(kHold, kHold, [](AmpDhtProtocolConfig& cfg) { cfg.helpers = {cfg.helpers.front()}; });
  asker.h->io_b->SetDropRate(1.0);
  const int64_t start = asker.h->clock->NowMs();
  const FoundRoe found = asker.Find(kNobody, 40'000);
  EXPECT_EQ(CodeOf(found), Err::NobodyAnswered) << (found ? "" : found.error().message);
  EXPECT_LT(asker.h->clock->NowMs() - start, kHelpedLookupBudgetMs);
  EXPECT_EQ(asker.a->Stats().helped_lookups_out_of_time, 0u);
}

// The budget lets go of the ask to B while B has not yet answered the channel's open. B's answer comes after: the
// channel it opened is closed at once, so B's end goes too, not at its 30 s read; the ask itself is never sent.
TEST(DhtHelpedLookupTest, AnOpenThatSettlesAfterTheLetGoIsClosedAtOnce) {
  Asker asker = Asker::Scripted(kHold, kHold, RAndThenB);
  const FoundRoe found = FindWhileBIsSilentAtTheBudget(asker, true);
  EXPECT_EQ(CodeOf(found), Err::Timeout) << (found ? "" : found.error().message);
  EXPECT_EQ(asker.scripted_b.sessions->size(), 1u) << "B took the open";
  EXPECT_EQ(asker.scripted_b.closed->load(), 1u) << "and its channel was closed at once";
  EXPECT_EQ(asker.AsksB(), 0u) << "the ask was never sent";
  EXPECT_EQ(asker.a->Stats().helped_asks, 3u) << "R's two, and B's let go";
}

// The budget lets go of the ask to B while A's link to B is still coming up: once it is up, no channel is opened.
TEST(DhtHelpedLookupTest, ALinkThatComesUpAfterTheLetGoGetsNoChannel) {
  Asker asker = Asker::Scripted(kHold, kHold, RAndThenB);
  test::AmpMeshTripleHarness& h = *asker.h;
  ASSERT_FALSE(h.runtime_a->IsConnected(h.peer_id_b));
  const FoundRoe found = FindWhileBIsSilentAtTheBudget(asker, false);
  EXPECT_EQ(CodeOf(found), Err::Timeout);
  EXPECT_TRUE(h.runtime_a->IsConnected(h.peer_id_b)) << "the link came up after the let-go";
  EXPECT_TRUE(asker.scripted_b.sessions->empty()) << "and no channel was opened on it";
}

// At the lookup cap, the look for a query peer's own record is refused here (helped lookups, up to 24 s each, can hold
// every slot; here the look for the other query peer does, with a cap of one). That is no miss, so the look is not
// backed off (60 s and more) but made at its next turn, 15 s on.
TEST(DhtHelpedLookupTest, ALookForAQueryPeerRefusedAtTheCapIsNotBackedOff) {
  auto looks = std::make_shared<std::map<std::string, size_t>>();
  const auto count_looks = [looks](const common::Object& request, size_t) -> std::optional<common::Object> {
    const std::string target = request.getString("peer_id").value_or("");
    if (request.getString("op").value_or("") == "find_peer") {
      ++(*looks)[target];
    }
    return Result(target, std::nullopt);
  };
  Asker asker = Asker::Scripted(count_looks, count_looks, [](AmpDhtProtocolConfig& cfg) {
    cfg.participate = true;
    cfg.query_peer_keys = cfg.helpers; // B and R
    cfg.tunables.max_concurrent_lookups = 1;
  });
  test::AmpMeshTripleHarness& h = *asker.h;
  const auto looked_for = [&](const std::string& peer) { return looks->contains(peer) ? looks->at(peer) : 0; };
  // A's ticks, as a mesh host gives them (the first ran at Start: that turn looked for one query peer and refused the
  // other here).
  const auto round = [&] {
    h.PumpAll();
    asker.a->Tick();
  };
  for (int i = 0; i < 3000; ++i) {
    round();
  }
  const bool b_refused = looked_for(h.peer_id_b) == 0;
  const std::string refused = b_refused ? h.peer_id_b : h.peer_id_r;
  ASSERT_EQ(looked_for(b_refused ? h.peer_id_r : h.peer_id_b) > 0, true);
  ASSERT_EQ(looked_for(refused), 0u);
  // The next turn, 15 s on, looks it up: well before a back-off's 60 s.
  const int64_t first_turn_done = h.clock->NowMs();
  for (int i = 0; i < 20'000 && looked_for(refused) == 0; ++i) {
    round();
  }
  EXPECT_GT(looked_for(refused), 0u);
  EXPECT_LE(h.clock->NowMs() - first_turn_done, int64_t{DhtClient::kWarmSeconds} * 1000);
}

TEST(DhtHelpedLookupTest, TheModeAndOrderInForceAreReadable) {
  auto created = test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created));
  test::AmpMeshTripleHarness& h = **created;
  AmpDhtProtocol node(*h.runtime_a);
  const auto configure = [&](const std::function<void(AmpDhtProtocolConfig&)>& tune) {
    AmpDhtProtocolConfig cfg = Asker::ConfigFor(h.peer_id_a, h.ma_a, h.alice, {});
    tune(cfg);
    node.Configure(cfg);
  };
  const auto status = [&] { return common::TryParseObject(node.FormatOpsStatusJson()).value_or(common::Object{}); };

  configure([](AmpDhtProtocolConfig&) {});
  EXPECT_EQ(node.Lookup(), DhtLookupMode::QueryPeers) << "unset, not taking part: today's";
  configure([](AmpDhtProtocolConfig& cfg) { cfg.participate = true; });
  EXPECT_EQ(node.Lookup(), DhtLookupMode::Walk) << "unset, taking part: today's";
  EXPECT_EQ(status().getString("lookup").value_or(""), "walk");
  configure([](AmpDhtProtocolConfig& cfg) { cfg.lookup = DhtLookupMode::Walk; });
  EXPECT_EQ(node.Lookup(), DhtLookupMode::QueryPeers) << "Walk needs participate";
  EXPECT_EQ(status().getString("lookup").value_or(""), "query_peers");
  EXPECT_FALSE(status().getObject("helped"));
  configure([](AmpDhtProtocolConfig& cfg) {
    cfg.participate = true;
    cfg.lookup = DhtLookupMode::QueryPeers;
  });
  EXPECT_EQ(node.Lookup(), DhtLookupMode::QueryPeers);

  configure([](AmpDhtProtocolConfig& cfg) {
    cfg.lookup = DhtLookupMode::Helped;
    cfg.helper_order = DhtHelperOrder::ByTarget;
    cfg.helper_order_secret = std::vector<uint8_t>(kHelperOrderSecretLeastBytes - 1, 1);
  });
  EXPECT_EQ(node.Lookup(), DhtLookupMode::Helped);
  EXPECT_EQ(node.HelperOrder(), DhtHelperOrder::InTurn) << "a secret too short refuses ByTarget";
  const common::Object helped_status = status();
  EXPECT_EQ(helped_status.getString("lookup").value_or(""), "helped");
  ASSERT_TRUE(helped_status.getObject("helped"));
  EXPECT_EQ(helped_status.getObject("helped")->getString("helper_order").value_or(""), "in_turn");
  configure([](AmpDhtProtocolConfig& cfg) {
    cfg.lookup = DhtLookupMode::Helped;
    cfg.helper_order = DhtHelperOrder::ByTarget;
    cfg.helper_order_secret = std::vector<uint8_t>(kHelperOrderSecretLeastBytes, 1);
  });
  EXPECT_EQ(node.HelperOrder(), DhtHelperOrder::ByTarget);
  configure([](AmpDhtProtocolConfig& cfg) {
    cfg.lookup = DhtLookupMode::Helped;
    cfg.helper_order = DhtHelperOrder::ByTarget;
  });
  EXPECT_EQ(node.HelperOrder(), DhtHelperOrder::ByTarget) << "none given: one is drawn";
  EXPECT_EQ(status().getObject("helped")->getString("helper_order").value_or(""), "by_target");
}

} // namespace
} // namespace pp::mesh
