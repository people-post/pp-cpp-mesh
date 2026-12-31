// The client's side of seats (docs/contracts/MEDIA_RELAY_SEATS.md): the seat function is asked a name at the quote and
// a name and key at the attach and each rekey, for the relay the link authenticated; an empty answer sends nothing; a
// keyed quote falls back to v1 only where the caller allowed it and the relay serves no seats; Rekey answers each of its
// outcomes once; Detach waits out a running call, and after it the function is never called.

#include "mesh/l4/media_relay/MediaRelayErr.h"
#include "mesh/l4/media_relay/MediaRelaySeat.h"
#include "mesh/l4/media_relay/client/MediaRelayClientCoordinator.h"
#include "mesh/l4/media_relay/serve/MediaRelayServer.h"

#include "amp/L3/ChannelSession.h"
#include "common/ValueJson.h"
#include "mesh/l4/shared/L4ProtocolIds.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace pp::mesh {
namespace {

using namespace std::chrono_literals;

MediaRelayName Name(const uint8_t n) {
  MediaRelayName name{};
  name.fill(n);
  return name;
}

MediaRelaySeatKey Key(const uint8_t n) {
  std::vector<uint8_t> bytes(kMediaRelaySeatKeyBytes, n);
  return std::move(*MediaRelaySeatKey::CopyOf(bytes));
}

/** A caller's seat function: one name, the key it holds now; records what it was asked. */
struct Seats {
  std::mutex mu;
  MediaRelayName name = Name(1);
  uint8_t key = 1;
  bool answer = true;
  bool with_key = true;
  std::vector<std::pair<std::string, MediaRelaySeatAsk>> asked;

  size_t Asked() {
    std::lock_guard lock(mu);
    return asked.size();
  }

  MediaRelaySeatFn Fn() {
    return [this](const std::string& relay, const MediaRelaySeatAsk ask) -> std::optional<MediaRelaySeatAnswer> {
      std::lock_guard lock(mu);
      asked.emplace_back(relay, ask);
      if (!answer) {
        return std::nullopt;
      }
      MediaRelaySeatAnswer out;
      out.name = name;
      if (ask == MediaRelaySeatAsk::NameAndKey && with_key) {
        out.seat_key.emplace(Key(key));
      }
      return out;
    };
  }
};

class MediaRelaySeatClientTest : public ::testing::Test {
protected:
  void SetUp() override {
    auto created = test::AmpMeshHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
    h_ = std::move(*created);
    ASSERT_TRUE(static_cast<bool>(h_->runtime_a->RegisterEndpoint("hop", h_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(h_->runtime_b->RegisterEndpoint("client", h_->ma_a)));
    hop_ = std::make_unique<MediaRelayServer>(*h_->runtime_b);
    hop_client_ = std::make_unique<MediaRelayClientCoordinator>(*h_->runtime_b, hop_.get());
    client_ = std::make_unique<MediaRelayClientCoordinator>(*h_->runtime_a);
    hop_->Start();
    hop_client_->Start();
    client_->Start();
  }

  void TearDown() override {
    client_->Stop();
    hop_client_->Stop();
    hop_->Stop();
    client_.reset();
    hop_client_.reset();
    hop_.reset();
    h_.reset();
  }

  template <typename Result>
  struct Wait {
    std::atomic<bool> done{false};
    MediaRelayRoe<Result> result = MediaRelayFailure::Of(MediaRelayErr::Generic, "pending");
    std::function<void(MediaRelayRoe<Result>)> Fn() {
      return [this](MediaRelayRoe<Result> r) {
        result = std::move(r);
        done.store(true, std::memory_order_release);
      };
    }
  };

  MediaRelayRoe<MediaRelayQuote> Quote(MediaRelayClientCoordinator& client, MediaRelaySeatFn seat,
                                       std::optional<std::string> v1_session_id = std::nullopt,
                                       const bool data = false) {
    MediaRelayQuoteRequest req;
    req.participants = 2;
    req.data = data;
    req.seat = std::move(seat);
    req.v1_session_id = std::move(v1_session_id);
    Wait<MediaRelayQuote> wait;
    EXPECT_TRUE(client.StartQuote("hop", req, wait.Fn(), 8000));
    h_->PumpUntil([&] { return wait.done.load(); }, 2000);
    EXPECT_TRUE(wait.done.load());
    return std::move(wait.result);
  }

  MediaRelayRoe<MediaRelayAttachResult> Attach(
      const MediaRelayQuote& quote, MediaRelaySeatFn seat, std::optional<std::string> v1_session_id = std::nullopt,
      std::function<void(MediaDataFrame)> on_frame = [](MediaDataFrame) {}) {
    Wait<MediaRelayAttachResult> wait;
    EXPECT_TRUE(client_->StartSeatAttach("hop", quote, std::move(seat), std::move(v1_session_id), std::move(on_frame),
                                         wait.Fn(), 8000));
    h_->PumpUntil([&] { return wait.done.load(); }, 2000);
    EXPECT_TRUE(wait.done.load());
    return std::move(wait.result);
  }

  std::optional<MediaRelayRekey> Rekey(MediaRelayClientCoordinator& client, const MediaRelaySeatHandle seat) {
    std::optional<MediaRelayRekey> outcome;
    client.Rekey(seat, [&outcome](const MediaRelayRekey r) {
      EXPECT_FALSE(outcome.has_value()) << "done once";
      outcome = r;
    });
    h_->PumpUntil([&] { return outcome.has_value(); }, 2000);
    return outcome;
  }

  /** A seat at the hop, as a caller takes one. */
  MediaRelaySeatHandle Seated(Seats& seats) {
    auto quote = Quote(*client_, seats.Fn());
    EXPECT_TRUE(static_cast<bool>(quote)) << quote.error().message;
    if (!quote) {
      return {};
    }
    auto attached = Attach(*quote, seats.Fn());
    EXPECT_TRUE(static_cast<bool>(attached)) << attached.error().message;
    return attached ? attached->seat : MediaRelaySeatHandle{};
  }

  std::unique_ptr<test::AmpMeshHarness> h_;
  std::unique_ptr<MediaRelayServer> hop_;
  std::unique_ptr<MediaRelayClientCoordinator> hop_client_;
  std::unique_ptr<MediaRelayClientCoordinator> client_;
};

TEST_F(MediaRelaySeatClientTest, AKeyedQuoteAsksTheNameAndTheAttachTheKeyOfTheAuthenticatedRelay) {
  Seats seats;
  auto quote = Quote(*client_, seats.Fn());
  ASSERT_TRUE(static_cast<bool>(quote)) << quote.error().message;
  EXPECT_EQ(quote->seat_version, 2);
  ASSERT_TRUE(quote->seat_name.has_value());
  EXPECT_EQ(*quote->seat_name, seats.name);
  ASSERT_EQ(seats.Asked(), 1u);
  EXPECT_EQ(seats.asked[0].first, h_->peer_id_b) << "the PeerId the link authenticated, not the dial key";
  EXPECT_EQ(seats.asked[0].second, MediaRelaySeatAsk::Name);

  auto attached = Attach(*quote, seats.Fn());
  ASSERT_TRUE(static_cast<bool>(attached)) << attached.error().message;
  EXPECT_TRUE(attached->seat);
  ASSERT_EQ(seats.Asked(), 2u);
  EXPECT_EQ(seats.asked[1].first, h_->peer_id_b);
  EXPECT_EQ(seats.asked[1].second, MediaRelaySeatAsk::NameAndKey);
  EXPECT_TRUE(client_->IsAttached());
  EXPECT_EQ(hop_->RuntimeStats().active_participants, 1u);
}

TEST_F(MediaRelaySeatClientTest, AnEmptyAnswerSendsNothing) {
  Seats none;
  none.answer = false;
  auto quote = Quote(*client_, none.Fn());
  ASSERT_FALSE(static_cast<bool>(quote));
  EXPECT_EQ(quote.error().GetCode(), MediaRelayErr::NoSeatAnswer);

  Seats seats;
  auto quoted = Quote(*client_, seats.Fn());
  ASSERT_TRUE(static_cast<bool>(quoted));
  Seats keyless;
  keyless.with_key = false;
  auto attached = Attach(*quoted, keyless.Fn());
  ASSERT_FALSE(static_cast<bool>(attached));
  EXPECT_EQ(attached.error().GetCode(), MediaRelayErr::NoSeatAnswer);
  quoted = Quote(*client_, seats.Fn()); // a quote is accepted once
  ASSERT_TRUE(static_cast<bool>(quoted));
  Seats other;
  other.name = Name(9); // not the quote's
  attached = Attach(*quoted, other.Fn());
  ASSERT_FALSE(static_cast<bool>(attached));
  EXPECT_EQ(attached.error().GetCode(), MediaRelayErr::NoSeatAnswer);
  EXPECT_EQ(hop_->RuntimeStats().active_participants, 0u);
}

TEST_F(MediaRelaySeatClientTest, RekeysAreRecordedInCallOrder) {
  Seats seats;
  const MediaRelaySeatHandle seat = Seated(seats);
  ASSERT_TRUE(seat);
  std::vector<MediaRelayRekey> outcomes;
  {
    std::lock_guard lock(seats.mu);
    seats.key = 2;
  }
  client_->Rekey(seat, [&](const MediaRelayRekey r) { outcomes.push_back(r); });
  client_->Rekey(seat, [&](const MediaRelayRekey r) { outcomes.push_back(r); });
  h_->PumpUntil([&] { return outcomes.size() == 2; }, 2000);
  ASSERT_EQ(outcomes.size(), 2u);
  EXPECT_EQ(outcomes[0], MediaRelayRekey::Recorded);
  EXPECT_EQ(outcomes[1], MediaRelayRekey::Recorded) << "the same key again is answered ok";
  EXPECT_EQ(seats.Asked(), 4u);
}

TEST_F(MediaRelaySeatClientTest, ARekeySaysWhyItWasNotRecorded) {
  Seats seats;
  const MediaRelaySeatHandle seat = Seated(seats);
  ASSERT_TRUE(seat);
  {
    std::lock_guard lock(seats.mu);
    seats.answer = false;
  }
  EXPECT_EQ(Rekey(*client_, seat), MediaRelayRekey::NoAnswer);
  {
    std::lock_guard lock(seats.mu);
    seats.answer = true;
    seats.name = Name(7); // not the seat's
  }
  EXPECT_EQ(Rekey(*client_, seat), MediaRelayRekey::NoAnswer);
  EXPECT_EQ(Rekey(*client_, MediaRelaySeatHandle{999}), MediaRelayRekey::NoSeat);

  // Replaced by another attach: the old handle names no seat.
  {
    std::lock_guard lock(seats.mu);
    seats.name = Name(1);
  }
  const MediaRelaySeatHandle second = Seated(seats);
  ASSERT_TRUE(second);
  EXPECT_FALSE(second == seat);
  EXPECT_EQ(Rekey(*client_, seat), MediaRelayRekey::NoSeat);
  EXPECT_EQ(Rekey(*client_, second), MediaRelayRekey::Recorded);

  // After Detach: no seat, and the function is not asked.
  client_->Detach();
  const size_t asked = seats.Asked();
  EXPECT_EQ(Rekey(*client_, second), MediaRelayRekey::NoSeat);
  EXPECT_EQ(seats.Asked(), asked);

  MediaRelayClientCoordinator stopped(*h_->runtime_a);
  EXPECT_EQ(Rekey(stopped, second), MediaRelayRekey::NotAttached);
}

// A relay serving only control v1: a keyed quote falls back to an older one only when the caller gave the id, and is
// answered seat_version 1; a relay that serves seats is never asked v1.
TEST_F(MediaRelaySeatClientTest, AKeyedQuoteFallsBackToV1OnlyWhereAllowedAndNeeded) {
  hop_->Stop();
  std::mutex mu;
  std::vector<std::string> heard;
  std::vector<int> served{1};
  std::vector<std::shared_ptr<pp::amp::ChannelSession>> sessions;
  h_->runtime_b->SetProtocolHandler(
      kMediaRelayProtocolId, [&](pp::amp::LinkHandle, const std::string& remote_peer_id, const uint32_t channel_id) {
        auto holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
        *holder = h_->runtime_b->BindChannel(
            remote_peer_id, channel_id, pp::amp::MediaRelayClientChannelPolicy(),
            [&, holder](Roe<std::vector<uint8_t>> frame) {
              if (!frame || !*holder) {
                return true;
              }
              const std::string text(frame->begin(), frame->end());
              {
                std::lock_guard lock(mu);
                heard.push_back(text);
              }
              const auto root = common::TryParseObject(text);
              std::string answer;
              if (root && root->getIf<int64_t>("v").value_or(1) >= 2) {
                answer = served.size() == 1
                             ? R"({"v":1,"ok":false,"code":"bad_version","supported_versions":[1],"error":"v1 only"})"
                             : R"({"v":1,"ok":false,"code":"bad_version","supported_versions":[1,2],"error":"no"})";
              } else {
                answer = R"({"v":1,"ok":true,"op":"quote","quote_id":"q-old","A_up":0,"A_down":0,"B_up":0,"B_down":0})";
              }
              (void)(*holder)->Send(std::vector<uint8_t>(answer.begin(), answer.end()));
              return true;
            });
        sessions.push_back(*holder);
      });

  Seats seats;
  auto refused = Quote(*client_, seats.Fn());
  ASSERT_FALSE(static_cast<bool>(refused));
  EXPECT_EQ(refused.error().GetCode(), MediaRelayErr::VersionMismatch);

  auto older = Quote(*client_, seats.Fn(), std::string("call-older"));
  ASSERT_TRUE(static_cast<bool>(older)) << older.error().message;
  EXPECT_EQ(older->seat_version, 1);
  EXPECT_FALSE(older->seat_name.has_value());
  {
    std::lock_guard lock(mu);
    ASSERT_FALSE(heard.empty());
    EXPECT_NE(heard.back().find(R"("call_id":"call-older")"), std::string::npos) << heard.back();
    for (size_t i = 0; i + 1 < heard.size(); ++i) {
      EXPECT_EQ(heard[i].find("call-older"), std::string::npos) << "the id goes only to the v1 quote: " << heard[i];
    }
  }

  served = {1, 2}; // says it serves seats: no fallback, and the id is never sent
  const size_t before = heard.size();
  auto not_older = Quote(*client_, seats.Fn(), std::string("call-never"));
  ASSERT_FALSE(static_cast<bool>(not_older));
  EXPECT_EQ(not_older.error().GetCode(), MediaRelayErr::VersionMismatch);
  std::lock_guard lock(mu);
  for (size_t i = before; i < heard.size(); ++i) {
    EXPECT_EQ(heard[i].find("call-never"), std::string::npos) << heard[i];
  }
  h_->runtime_b->RemoveProtocolHandler(kMediaRelayProtocolId);
}

TEST_F(MediaRelaySeatClientTest, AKeyFullRefusalIsItsOwnCode) {
  hop_->SetLegacyAttach(false); // a session admitting older seats holds P seats in all
  hop_->SetPeersPerKeyForTest(1);
  Seats seats;
  auto local = hop_client_->AttachAsLocalSeat(seats.Fn(), [](MediaDataFrame) {});
  ASSERT_TRUE(static_cast<bool>(local)) << local.error().message;
  auto quote = Quote(*client_, seats.Fn());
  ASSERT_TRUE(static_cast<bool>(quote));
  auto attached = Attach(*quote, seats.Fn());
  ASSERT_FALSE(static_cast<bool>(attached));
  EXPECT_EQ(attached.error().GetCode(), MediaRelayErr::KeyFull);
}

TEST_F(MediaRelaySeatClientTest, TheLocalSeatAsksInlineAndRekeysOnTheLane) {
  Seats seats;
  std::thread::id asked_on;
  MediaRelaySeatFn fn = [&seats, &asked_on](const std::string& relay, const MediaRelaySeatAsk ask) {
    asked_on = std::this_thread::get_id();
    return seats.Fn()(relay, ask);
  };
  auto local = hop_client_->AttachAsLocalSeat(fn, [](MediaDataFrame) {});
  ASSERT_TRUE(static_cast<bool>(local)) << local.error().message;
  EXPECT_TRUE(local->seat);
  EXPECT_EQ(asked_on, std::this_thread::get_id()) << "inline, on the caller's thread";
  ASSERT_EQ(seats.Asked(), 1u);
  EXPECT_EQ(seats.asked[0].first, h_->peer_id_b) << "this node's own PeerId";
  EXPECT_TRUE(hop_->LocalSeatedAt(seats.name, h_->peer_id_b));

  {
    std::lock_guard lock(seats.mu);
    seats.key = 2;
  }
  EXPECT_EQ(Rekey(*hop_client_, local->seat), MediaRelayRekey::Recorded);
  {
    std::lock_guard lock(seats.mu);
    seats.answer = false;
  }
  EXPECT_EQ(Rekey(*hop_client_, local->seat), MediaRelayRekey::NoAnswer);
  hop_client_->Detach();
  EXPECT_EQ(Rekey(*hop_client_, local->seat), MediaRelayRekey::NoSeat);
}

// Detach returns only once a seat function call running on another thread returned; after it none is made.
TEST_F(MediaRelaySeatClientTest, DetachWaitsOutARunningSeatCall) {
  Seats seats;
  // A seat already taken: Detach drops it after it cuts the seats, so its drop shows that Detach has begun.
  ASSERT_TRUE(static_cast<bool>(hop_client_->AttachAsLocalSeat(seats.Fn(), [](MediaDataFrame) {})));
  ASSERT_TRUE(hop_->IsLocalAttached());
  std::atomic<bool> entered{false};
  std::atomic<bool> release{false};
  MediaRelaySeatFn slow = [&](const std::string& relay, const MediaRelaySeatAsk ask) {
    entered = true;
    while (!release.load()) {
      std::this_thread::sleep_for(1ms);
    }
    return seats.Fn()(relay, ask);
  };
  std::optional<MediaRelayRoe<MediaRelayAttachResult>> attached;
  std::thread attaching([&] { attached = hop_client_->AttachAsLocalSeat(slow, [](MediaDataFrame) {}); });
  while (!entered.load()) {
    std::this_thread::sleep_for(1ms);
  }
  std::atomic<bool> detached{false};
  std::thread detaching([&] {
    hop_client_->Detach();
    detached = true;
  });
  const auto until = std::chrono::steady_clock::now() + 10s;
  while (hop_->IsLocalAttached() && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_FALSE(hop_->IsLocalAttached()) << "Detach did not begin";
  EXPECT_FALSE(detached.load()) << "a call is still running";
  release = true;
  detaching.join();
  attaching.join();
  EXPECT_TRUE(detached.load());
  // The seat asked for before the Detach is not taken after it: the caller has left.
  ASSERT_TRUE(attached.has_value());
  ASSERT_FALSE(static_cast<bool>(*attached));
  EXPECT_EQ(attached->error().GetCode(), MediaRelayErr::Aborted);
  EXPECT_FALSE(hop_client_->IsLocalHopAttached());
  EXPECT_FALSE(hop_->LocalSeatedAt(seats.name, h_->peer_id_b));
}

// A `key` the relay answers after its wait was answered NotRecorded, and keeps its place: the late answer is its own,
// not the next key's, which waits for its own.
TEST_F(MediaRelaySeatClientTest, ALateKeyAnswerIsItsOwnNotTheNextKeys) {
  Seats seats;
  const MediaRelaySeatHandle seat = Seated(seats);
  ASSERT_TRUE(seat);
  hop_->SetHoldKeyAnswersForTest(true);
  client_->SetRekeyWaitForTest(0ms);
  EXPECT_EQ(Rekey(*client_, seat), MediaRelayRekey::NotRecorded) << "no answer in its wait";

  client_->SetRekeyWaitForTest(10s);
  std::optional<MediaRelayRekey> second;
  client_->Rekey(seat, [&second](const MediaRelayRekey r) { second = r; });
  for (int i = 0; i < 50; ++i) {
    h_->PumpBoth();
  }
  ASSERT_TRUE(hop_->ReleaseKeyAnswerForTest()) << "the first key's answer, late";
  for (int i = 0; i < 50; ++i) {
    h_->PumpBoth();
  }
  EXPECT_FALSE(second.has_value()) << "the late answer was the first key's";
  ASSERT_TRUE(hop_->ReleaseKeyAnswerForTest());
  h_->PumpUntil([&] { return second.has_value(); }, 500);
  EXPECT_EQ(second, MediaRelayRekey::Recorded);
}

// A `key` sent when the seat's channel ends is answered then (NotRecorded), not at its wait nor at the next activity.
TEST_F(MediaRelaySeatClientTest, AKeyWaitingWhenTheChannelEndsIsAnsweredThen) {
  Seats seats;
  const MediaRelaySeatHandle seat = Seated(seats);
  ASSERT_TRUE(seat);
  hop_->SetHoldKeyAnswersForTest(true);
  client_->SetRekeyWaitForTest(10s);
  std::optional<MediaRelayRekey> outcome;
  client_->Rekey(seat, [&outcome](const MediaRelayRekey r) { outcome = r; });
  for (int i = 0; i < 50; ++i) {
    h_->PumpBoth();
  }
  ASSERT_FALSE(outcome.has_value()) << "the relay holds its answer";
  hop_->Stop(); // the relay goes: the seat's control channel ends
  h_->PumpUntil([&] { return outcome.has_value(); }, 200);
  EXPECT_EQ(outcome, MediaRelayRekey::NotRecorded);
}

// What links exist for: a seat gets a publisher's media, and a `repair` is answered or asked of it, only while the two
// are linked (MEDIA_FRAMES § Keys and links); a subscription is kept while unlinked. Here the publisher is the relay's
// own seat, the subscriber the guest's, on its data lane.
TEST_F(MediaRelaySeatClientTest, MediaAndRepairsStayInsideLinks) {
  hop_->SetLegacyAttach(false); // a legacy session links every seat
  std::mutex mu;
  std::vector<uint32_t> at_guest;
  std::vector<uint32_t> asked_of_hop;
  Seats guest; // key 1
  auto quote = Quote(*client_, guest.Fn(), std::nullopt, /*data=*/true);
  ASSERT_TRUE(static_cast<bool>(quote)) << quote.error().message;
  auto attached = Attach(*quote, guest.Fn(), std::nullopt, [&](MediaDataFrame frame) {
    std::lock_guard lock(mu);
    at_guest.push_back(frame.seq);
  });
  ASSERT_TRUE(static_cast<bool>(attached)) << attached.error().message;
  client_->StartClientFrameReader();
  h_->PumpUntil([&] { return hop_->RuntimeStats().data_lane_participants == 1; }, 800);
  ASSERT_EQ(hop_->RuntimeStats().data_lane_participants, 1u);
  Seats own;
  own.key = 2; // no key live for both
  auto local = hop_client_->AttachAsLocalSeat(own.Fn(), [](MediaDataFrame) {});
  ASSERT_TRUE(static_cast<bool>(local)) << local.error().message;
  hop_client_->SetRepairHandler([&](uint16_t, std::vector<uint32_t> seqs) {
    std::lock_guard lock(mu);
    asked_of_hop.insert(asked_of_hop.end(), seqs.begin(), seqs.end());
  });
  constexpr uint16_t data = DataChannel(2);
  const auto frame = [](const uint32_t seq) {
    MediaDataFrame out;
    out.stream_id = 5;
    out.channel_id = data;
    out.channel_type = MediaChannelTypeFor(data);
    out.seq = seq;
    out.payload.assign(40, static_cast<uint8_t>(seq));
    return out;
  };
  const auto pump = [&] {
    for (int i = 0; i < 40; ++i) {
      h_->PumpBoth();
    }
  };
  ASSERT_TRUE(client_->Subscribe(5, data));
  pump();
  for (const uint32_t seq : {1u, 2u}) {
    ASSERT_TRUE(hop_client_->SendFrame(frame(seq)));
  }
  pump();
  ASSERT_TRUE(client_->RequestRepair(5, data, {1, 3}));
  pump();
  {
    std::lock_guard lock(mu);
    EXPECT_TRUE(at_guest.empty()) << "unlinked: no media, and no repair answered";
    EXPECT_TRUE(asked_of_hop.empty()) << "unlinked: no repair asked of the publisher";
  }

  {
    std::lock_guard lock(own.mu);
    own.key = 1;
  }
  ASSERT_EQ(Rekey(*hop_client_, local->seat), MediaRelayRekey::Recorded); // key 1 is now current for both
  ASSERT_TRUE(hop_client_->SendFrame(frame(4)));
  h_->PumpUntil(
      [&] {
        std::lock_guard lock(mu);
        return !at_guest.empty();
      },
      400);
  ASSERT_TRUE(client_->RequestRepair(5, data, {1, 3}));
  h_->PumpUntil(
      [&] {
        std::lock_guard lock(mu);
        return at_guest.size() >= 2 && !asked_of_hop.empty();
      },
      400);
  std::lock_guard lock(mu);
  EXPECT_EQ(at_guest, (std::vector<uint32_t>{4, 1})) << "the subscription was kept; 1 again, from the window";
  EXPECT_EQ(asked_of_hop, std::vector<uint32_t>{3}) << "3 asked of the linked publisher";
}

} // namespace
} // namespace pp::mesh
