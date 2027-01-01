// The punch target's caps on a server (docs/PEER_REACH.md § 4.2b): an offer past an introducer's sessions is declined
// before anything is booked; a session's place comes back however the session ends; an introducer's minute ends with
// its link. A (the introducer, by hand) ↔ B (the target).

#include "mesh/reachability/PunchTargetAdmission.h"
#include "mesh/reachability/punch/AmpPunchCoordinator.h"
#include "mesh/reachability/punch/PunchLogic.h"
#include "mesh/reachability/punch/PunchTypes.h"

#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/AdpMultiaddr.h"
#include "common/ValueJson.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

const char* const kOther = "QmYyQSo1c1Ym7orWxLYvCrM2EmxFTANf8wXmmE7DWjhx5N"; // a peer nobody runs

/** One punch channel A opened to B, by hand. */
struct Session {
  std::shared_ptr<pp::amp::ChannelSession> session;
  std::vector<std::string> frames;
  bool closed = false;
};

class Bench {
public:
  static std::unique_ptr<Bench> Make() {
    auto bench = std::unique_ptr<Bench>(new Bench());
    auto created = test::AmpMeshHarness::Create();
    EXPECT_TRUE(static_cast<bool>(created)) << (created ? "" : created.error().message);
    if (!created) {
      return nullptr;
    }
    bench->h_ = std::move(*created);
    EXPECT_TRUE(static_cast<bool>(bench->h_->runtime_a->RegisterEndpoint("server", bench->h_->ma_b)));
    bench->punch_ = std::make_unique<AmpPunchCoordinator>(*bench->h_->runtime_b);
    bench->punch_->SetLocalCandidateAddrs({bench->h_->ma_b});
    bench->punch_->Start();
    return bench->Connect() ? std::move(bench) : nullptr;
  }
  ~Bench() {
    for (auto& s : sessions_) {
      if (s->session) {
        s->session->Close();
      }
    }
    if (punch_) {
      punch_->Stop();
    }
  }

  bool Connect() {
    bool linked = false;
    h_->runtime_a->EnsureAssociation("server", [&linked](pp::amp::LinkRoe link) { linked = static_cast<bool>(link); });
    h_->PumpUntil([&] { return linked; }, 2000);
    return linked;
  }

  /** A punch channel from A, open, with `json` sent on it. */
  std::shared_ptr<Session> Open(const std::string& json) {
    if (++opens_ % 32 == 0) {
      h_->clock->Advance(1100); // Amp's channel opens a peer may make a second
    }
    auto out = std::make_shared<Session>();
    std::optional<uint32_t> channel;
    bool failed = false;
    pp::amp::ChannelPolicy policy = pp::amp::ControlJsonChannelPolicy();
    policy.read_once = false;
    h_->runtime_a->OpenChannel("server", kAmpPunchProtocolId, policy, [&](const pp::amp::ChannelRoe& opened) {
      opened ? (void)(channel = *opened) : (void)(failed = true);
    });
    h_->PumpUntil([&] { return channel.has_value() || failed; });
    if (!channel) {
      ADD_FAILURE() << "no channel";
      return out;
    }
    std::optional<bool> open;
    h_->runtime_a->AwaitChannelOpen("server", *channel, std::chrono::milliseconds(10000),
                                    [&open](const pp::amp::ChannelOpenRoe& r) { open = static_cast<bool>(r); });
    h_->PumpUntil([&] { return open.has_value(); });
    std::weak_ptr<Session> weak = out;
    out->session = h_->runtime_a->BindChannel(
        "server", *channel, policy,
        [weak](Roe<std::vector<uint8_t>> frame) {
          const auto s = weak.lock();
          if (!s) {
            return false;
          }
          if (!frame) {
            s->closed = true;
            return false;
          }
          s->frames.emplace_back(frame->begin(), frame->end());
          return true;
        },
        [weak](const auto&) {
          if (const auto s = weak.lock()) {
            s->closed = true;
          }
        });
    sessions_.push_back(out);
    Send(*out, json);
    return out;
  }

  void Send(Session& s, const std::string& json) {
    if (s.session) {
      (void)s.session->Send(std::vector<uint8_t>(json.begin(), json.end()));
    }
  }

  /** The `n`th frame B sent on `s` (1-based), once it came. */
  std::optional<common::Object> Frame(Session& s, const size_t n) {
    h_->PumpUntil([&] { return s.frames.size() >= n || s.closed; }, 2000);
    if (s.frames.size() < n) {
      return std::nullopt;
    }
    return common::TryParseObject(s.frames[n - 1]);
  }

  /** An offer A sends as an introducer would; B answers candidates (taken) or a declined result. */
  static std::string Offer(const std::string& initiator) {
    return R"({"v":1,"op":"offer","initiator_peer_id":")" + initiator + R"(","addrs":[],"epoch_id":"ep-1",)" +
           R"("window_ms":500})";
  }
  static std::string Sync(const std::vector<std::string>& addrs, const int window_ms) {
    PunchSync sync;
    sync.epoch_id = "ep-1";
    sync.peer_addrs = addrs;
    sync.window_ms = window_ms;
    return EncodePunchSync(sync);
  }
  std::string DeadAddrOf(const std::string& peer_id) const {
    pp::adp::IpEndpoint dead = h_->addr_a;
    dead.port = static_cast<uint16_t>(dead.port + 7);
    return *pp::amp::FormatAdpMultiaddr(dead, peer_id);
  }

  /** "candidates" (taken), "declined", or what else B answered. */
  std::string Answer(Session& s) {
    const auto reply = Frame(s, 1);
    if (!reply) {
      return "none";
    }
    const std::string op = reply->getString("op").value_or("");
    if (op == "result") {
      const auto result = DecodePunchResult(*reply);
      return result && result->refusal == PunchRefusal::Declined ? "declined" : "result";
    }
    return op;
  }

  /** `n` sessions from A, each holding a place (its offer taken, its sync not sent). */
  std::vector<std::shared_ptr<Session>> Hold(const size_t n) {
    std::vector<std::shared_ptr<Session>> held;
    for (size_t i = 0; i < n; ++i) {
      held.push_back(Open(Offer(h_->peer_id_a)));
      EXPECT_EQ(Answer(*held.back()), "candidates") << i;
    }
    return held;
  }

  void Pump(const size_t rounds) {
    for (size_t i = 0; i < rounds; ++i) {
      h_->PumpBoth();
    }
  }

  std::unique_ptr<test::AmpMeshHarness> h_;
  std::unique_ptr<AmpPunchCoordinator> punch_;

private:
  Bench() = default;
  std::vector<std::shared_ptr<Session>> sessions_;
  size_t opens_ = 0;
};

TEST(PunchTargetCapsTest, AnOfferPastAnIntroducersSessionsIsDeclinedAndBooksNothing) {
  auto bench = Bench::Make();
  ASSERT_NE(bench, nullptr);
  const auto held = bench->Hold(kPunchTargetSessionsPerIntroducer);
  const auto past = bench->Open(Bench::Offer(kOther));
  bench->Send(*past, Bench::Sync({bench->DeadAddrOf(kOther)}, 500));
  EXPECT_EQ(bench->Answer(*past), "declined");
  bench->Pump(200);
  EXPECT_FALSE(bench->h_->runtime_b->GetLinkSnapshot(kOther).has_endpoint) << "booked though declined";
}

enum class End { Done, Refused, Failed, Stopped, ChannelGone, LinkGone };

const char* Name(const End end) {
  switch (end) {
    case End::Done:
      return "done";
    case End::Refused:
      return "refused";
    case End::Failed:
      return "failed";
    case End::Stopped:
      return "stopped";
    case End::ChannelGone:
      return "channel gone";
    case End::LinkGone:
      return "link gone";
  }
  return "?";
}

// A full introducer's sessions, one of which ends: its place is taken again by the next offer, whichever way it ended.
TEST(PunchTargetCapsTest, ASessionsPlaceComesBackHoweverItEnds) {
  for (const End end : {End::Done, End::Refused, End::Failed, End::Stopped, End::ChannelGone, End::LinkGone}) {
    SCOPED_TRACE(Name(end));
    auto bench = Bench::Make();
    ASSERT_NE(bench, nullptr);
    auto held = bench->Hold(kPunchTargetSessionsPerIntroducer - 1);
    const std::string initiator = end == End::Done ? bench->h_->peer_id_a : std::string(kOther);
    const auto ending = bench->Open(Bench::Offer(initiator));
    ASSERT_EQ(bench->Answer(*ending), "candidates");
    ASSERT_EQ(bench->Answer(*bench->Open(Bench::Offer(kOther))), "declined") << "full before it ends";

    switch (end) {
      case End::Done:
        bench->Send(*ending, Bench::Sync({bench->h_->ma_a}, 500));
        ASSERT_TRUE(bench->Frame(*ending, 2).has_value()) << "its result";
        break;
      case End::Failed:
        bench->Send(*ending, Bench::Sync({bench->DeadAddrOf(kOther)}, 500));
        bench->h_->PumpUntil([&] { return ending->frames.size() >= 2; }, 5000);
        ASSERT_GE(ending->frames.size(), 2u) << "its result";
        break;
      case End::Refused:
        bench->Send(*ending, "not json");
        ASSERT_TRUE(bench->Frame(*ending, 2).has_value()) << "its refusal";
        break;
      case End::Stopped:
        // Stopped mid-burst: the burst runs out its window (it holds the place till then), and answers nothing.
        bench->Send(*ending, Bench::Sync({bench->DeadAddrOf(kOther)}, 5000));
        bench->Pump(50);
        bench->punch_->Stop();
        bench->Pump(6000);
        bench->punch_->Start();
        break;
      case End::ChannelGone:
        ending->session->Close();
        bench->Pump(200);
        break;
      case End::LinkGone:
        (void)bench->h_->runtime_a->RequestDropLink("server");
        bench->h_->PumpUntil([&] { return !bench->h_->runtime_b->IsConnected(bench->h_->peer_id_a); }, 5000);
        ASSERT_TRUE(bench->Connect());
        held = bench->Hold(kPunchTargetSessionsPerIntroducer - 1); // every place came back with the link
        break;
    }
    EXPECT_EQ(bench->Answer(*bench->Open(Bench::Offer(kOther))), "candidates");
  }
}

// A burst outlives its channel: its place is held until the burst ends, then given back.
TEST(PunchTargetCapsTest, ABurstHoldsItsPlacePastItsChannel) {
  auto bench = Bench::Make();
  ASSERT_NE(bench, nullptr);
  const auto held = bench->Hold(kPunchTargetSessionsPerIntroducer - 1);
  const auto bursting = bench->Open(Bench::Offer(kOther));
  ASSERT_EQ(bench->Answer(*bursting), "candidates");
  bench->Send(*bursting, Bench::Sync({bench->DeadAddrOf(kOther)}, 5000));
  bench->Pump(50);
  bursting->session->Close();
  bench->Pump(200);
  EXPECT_EQ(bench->Answer(*bench->Open(Bench::Offer(kOther))), "declined") << "the burst still runs";
  bench->Pump(6000);
  EXPECT_EQ(bench->Answer(*bench->Open(Bench::Offer(kOther))), "candidates") << "the burst ended";
}

// An introducer's offers a minute: each session ended at once (its channel closed); past the minute's share the next
// is declined, until the introducer's link goes and a new one starts its minute again.
TEST(PunchTargetCapsTest, AnIntroducersMinuteEndsWithItsLink) {
  auto bench = Bench::Make();
  ASSERT_NE(bench, nullptr);
  for (size_t i = 0; i < kPunchTargetOffersPerIntroducerPerMinute; ++i) {
    const auto s = bench->Open(Bench::Offer(kOther));
    ASSERT_EQ(bench->Answer(*s), "candidates") << i;
    s->session->Close();
    bench->Pump(3);
  }
  ASSERT_EQ(bench->Answer(*bench->Open(Bench::Offer(kOther))), "declined");
  (void)bench->h_->runtime_a->RequestDropLink("server");
  bench->h_->PumpUntil([&] { return !bench->h_->runtime_b->IsConnected(bench->h_->peer_id_a); }, 5000);
  ASSERT_TRUE(bench->Connect());
  EXPECT_EQ(bench->Answer(*bench->Open(Bench::Offer(kOther))), "candidates");
}

} // namespace
} // namespace pp::mesh
