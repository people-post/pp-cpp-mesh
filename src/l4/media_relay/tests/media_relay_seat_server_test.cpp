// The relay's side of seats and keys (pp-specs contracts/media/MEDIA_FRAMES.md § Seats and keys): a seat is quoted and
// attached by its name and holds a key; two seats are linked while some key is live for both, and what a seat is told
// of publishers follows its links; keys only go forward; a name and a key take only so many seats; a session admits
// older seats (control v1) only where it was opened so. Seats here are spoken by hand (as a client of the contract
// would) against the relay's own seat, which is its local participant.

#include "mesh/l4/media_relay/MediaRelayErr.h"
#include "mesh/l4/media_relay/MediaRelayPublishers.h"
#include "mesh/l4/media_relay/MediaRelaySeat.h"
#include "mesh/l4/media_relay/serve/MediaRelayServer.h"

#include "amp/L3/ChannelSession.h"
#include "common/ValueJson.h"
#include "mesh/l4/shared/L4ProtocolIds.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace pp::mesh {
namespace {

using namespace std::chrono_literals;

MediaRelaySeatKey Key(const uint8_t n) {
  std::vector<uint8_t> bytes(kMediaRelaySeatKeyBytes, n);
  return std::move(*MediaRelaySeatKey::CopyOf(bytes));
}

std::string KeyText(const uint8_t n) {
  return MediaRelaySeatKeyText(Key(n));
}

/** A seat spoken by hand on its own control channel: every frame the relay sent it, and whether it ended. */
struct RawSeat {
  std::mutex mu;
  std::vector<std::string> frames;
  bool closed = false;
  std::shared_ptr<pp::amp::ChannelSession> session;
  /** Publishers it was told of, applied in order. */
  std::unordered_set<uint32_t> publishers;
  size_t publishers_seen = 0;
};

class MediaRelaySeatServerTest : public ::testing::Test {
protected:
  void SetUp() override {
    auto created = test::AmpMeshHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
    h_ = std::move(*created);
    ASSERT_TRUE(static_cast<bool>(h_->runtime_a->RegisterEndpoint("hop", h_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(h_->runtime_b->RegisterEndpoint("client", h_->ma_a)));
    hop_ = std::make_unique<MediaRelayServer>(*h_->runtime_b);
    hop_->Start();
  }

  void TearDown() override {
    if (hop_) {
      hop_->Stop();
    }
    seats_.clear();
    hop_.reset();
    h_.reset();
  }

  MediaRelayName NameOf(const std::string& session) const {
    auto name = MediaRelayNameAt(session, h_->peer_id_b);
    EXPECT_TRUE(static_cast<bool>(name));
    return name ? *name : MediaRelayName{};
  }

  RawSeat& Open() {
    auto seat = std::make_unique<RawSeat>();
    RawSeat* raw = seat.get();
    std::optional<uint32_t> channel;
    h_->runtime_a->OpenChannel("hop", kMediaRelayProtocolId, pp::amp::MediaRelayClientChannelPolicy(),
                               [&](const pp::amp::ChannelRoe& ch) {
                                 if (ch.isOk()) {
                                   channel = ch.value();
                                 }
                               });
    h_->PumpUntil([&] {
      return channel.has_value() && h_->runtime_a->GetChannelState(h_->runtime_a->SnapshotByDialKey("hop").handle,
                                                                   *channel) == pp::amp::ChannelState::Open;
    });
    EXPECT_TRUE(channel.has_value());
    raw->session = h_->runtime_a->BindChannel("hop", channel.value_or(0), pp::amp::MediaRelayClientChannelPolicy(),
                                              [raw](Roe<std::vector<uint8_t>> body) {
                                                std::lock_guard lock(raw->mu);
                                                if (body) {
                                                  raw->frames.emplace_back(body->begin(), body->end());
                                                } else {
                                                  raw->closed = true;
                                                }
                                                return true;
                                              });
    EXPECT_NE(raw->session, nullptr);
    seats_.push_back(std::move(seat));
    return *raw;
  }

  /** Send `json` on `seat` and answer the relay's next reply that is not a publishers announcement. */
  common::Object Ask(RawSeat& seat, const std::string& json) {
    size_t from = 0;
    {
      std::lock_guard lock(seat.mu);
      from = seat.frames.size();
    }
    EXPECT_TRUE(static_cast<bool>(seat.session->Send(std::vector<uint8_t>(json.begin(), json.end()))));
    std::optional<common::Object> reply;
    h_->PumpUntil([&] {
      std::lock_guard lock(seat.mu);
      for (size_t i = from; i < seat.frames.size(); ++i) {
        auto root = common::TryParseObject(seat.frames[i]);
        if (root && root->getString("op").value_or("") != "publishers") {
          reply = std::move(*root);
          return true;
        }
      }
      return false;
    });
    EXPECT_TRUE(reply.has_value()) << json;
    return reply.value_or(common::Object{});
  }

  /** Quote and accept `name` at v2 (offering publishers); the session token, or empty. */
  std::string Quote(RawSeat& seat, const std::string& name) {
    const common::Object quote =
        Ask(seat, R"({"v":2,"op":"quote","name":")" + name + R"(","participants":2,"publishers":true})");
    const std::string quote_id = quote.getString("quote_id").value_or("");
    EXPECT_FALSE(quote_id.empty()) << common::DumpJson(quote);
    const common::Object accept = Ask(seat, R"({"v":2,"op":"accept","quote_id":")" + quote_id + R"("})");
    return accept.getString("session_token").value_or("");
  }

  /** A seat under `name` holding `key_text`, as a client of the contract takes one: the relay's attach reply. */
  common::Object Seat(RawSeat& seat, const std::string& name, const std::string& key_text) {
    const std::string token = Quote(seat, name);
    return Ask(seat, R"({"v":2,"op":"attach","session_token":")" + token + R"(","name":")" + name +
                         R"(","seat_key":")" + key_text + R"("})");
  }

  /** An older seat (v1) in `call_id`, offering publishers: the relay's attach reply. */
  common::Object OlderSeat(RawSeat& seat, const std::string& call_id) {
    const common::Object quote =
        Ask(seat, R"({"v":1,"op":"quote","call_id":")" + call_id + R"(","participants":2,"publishers":true})");
    const std::string quote_id = quote.getString("quote_id").value_or("");
    if (quote_id.empty()) {
      return quote;
    }
    const common::Object accept = Ask(seat, R"({"v":1,"op":"accept","quote_id":")" + quote_id + R"("})");
    const std::string token = accept.getString("session_token").value_or("");
    return Ask(seat, R"({"v":1,"op":"attach","session_token":")" + token + R"(","call_id":")" + call_id +
                         R"(","auth":")" + call_id + R"("})");
  }

  /** Apply every publishers announcement `seat` got since the last call. */
  static void ReadPublishers(RawSeat& seat) {
    std::lock_guard lock(seat.mu);
    for (; seat.publishers_seen < seat.frames.size(); ++seat.publishers_seen) {
      auto root = common::TryParseObject(seat.frames[seat.publishers_seen]);
      if (root && root->getString("op").value_or("") == "publishers") {
        (void)ApplyMediaRelayPublishers(seat.publishers, MediaRelayPublishersFromJson(*root));
      }
    }
  }

  /** Pump until `seat` was told `stream` publishes (`want`), or the rounds ran out: what it holds. */
  bool HearsPublisher(RawSeat& seat, const uint32_t stream, const bool want, const size_t rounds = 400) {
    h_->PumpUntil(
        [&] {
          ReadPublishers(seat);
          return seat.publishers.contains(stream) == want;
        },
        rounds);
    ReadPublishers(seat);
    return seat.publishers.contains(stream);
  }

  void Publish(const uint32_t stream) {
    MediaDataFrame frame;
    frame.stream_id = stream;
    frame.channel_id = 0;
    frame.payload = {1, 2, 3};
    ASSERT_TRUE(hop_->SendLocal(frame));
    for (int i = 0; i < 20; ++i) {
      h_->PumpBoth();
    }
  }

  static bool IsClosed(RawSeat& seat) {
    std::lock_guard lock(seat.mu);
    return seat.closed || !seat.session || seat.session->IsClosed();
  }

  std::unique_ptr<test::AmpMeshHarness> h_;
  std::unique_ptr<MediaRelayServer> hop_;
  std::vector<std::unique_ptr<RawSeat>> seats_;
};

TEST_F(MediaRelaySeatServerTest, ASeatIsQuotedAndAttachedByItsNameAndAKey) {
  const std::string name = MediaRelayNameText(NameOf("session-a"));
  RawSeat& seat = Open();
  const common::Object attached = Seat(seat, name, KeyText(1));
  EXPECT_TRUE(attached.getIf<bool>("ok").value_or(false)) << common::DumpJson(attached);
  EXPECT_EQ(attached.getIf<int64_t>("v").value_or(0), 2);
  EXPECT_EQ(attached.getString("op").value_or(""), "attach");
  EXPECT_FALSE(IsClosed(seat));
}

TEST_F(MediaRelaySeatServerTest, AnAttachNeedsItsQuotesNameAndAKeyThatReads) {
  const std::string name = MediaRelayNameText(NameOf("session-b"));
  { // Another name than the quote's.
    RawSeat& seat = Open();
    const std::string token = Quote(seat, name);
    const common::Object reply =
        Ask(seat, R"({"v":2,"op":"attach","session_token":")" + token + R"(","name":")" +
                      MediaRelayNameText(NameOf("session-other")) + R"(","seat_key":")" + KeyText(1) + R"("})");
    EXPECT_EQ(reply.getString("code").value_or(""), "bad_request") << common::DumpJson(reply);
  }
  for (const std::string& key : {std::string(), std::string("not base64url!"), std::string("AAAA")}) {
    RawSeat& seat = Open();
    const common::Object reply = Seat(seat, name, key);
    EXPECT_EQ(reply.getString("code").value_or(""), "bad_request") << key << " " << common::DumpJson(reply);
    EXPECT_EQ(reply.getIf<int64_t>("v").value_or(0), 2);
  }
}

// Linked while some key is live for both: the publishers a seat is told of follow, as its keys and the relay's do.
TEST_F(MediaRelaySeatServerTest, SeatsAreLinkedWhileAKeyIsLiveForBoth) {
  hop_->SetLegacyAttach(false); // a legacy session links every seat
  hop_->SetKeyGraceForTest(50ms);
  hop_->SetPublishersSyncSpacingForTest(0ms); // the links, not the sync's pace (KeysBackToBackSyncOncePerSpacing)
  const MediaRelayName name = NameOf("session-links");
  RawSeat& seat = Open();
  ASSERT_TRUE(Seat(seat, MediaRelayNameText(name), KeyText(1)).getIf<bool>("ok").value_or(false));
  ASSERT_TRUE(hop_->AttachLocalSeat(name, Key(2), h_->peer_id_b, [](MediaDataFrame) {}));
  Publish(5);
  EXPECT_FALSE(HearsPublisher(seat, 5, true, 100)) << "no key is live for both";

  ASSERT_EQ(hop_->RekeyLocal(name, Key(1)), MediaRelaySeatKeys::KeyResult::Moved);
  EXPECT_TRUE(HearsPublisher(seat, 5, true)) << "key 1 is current for both";

  // The relay's seat moves on: key 1 stays live for it through the grace (the relay's own clock), then the link goes.
  ASSERT_EQ(hop_->RekeyLocal(name, Key(3)), MediaRelaySeatKeys::KeyResult::Moved);
  EXPECT_TRUE(HearsPublisher(seat, 5, false, 20)) << "within the grace";
  std::this_thread::sleep_for(80ms);
  EXPECT_FALSE(HearsPublisher(seat, 5, false)) << "key 1's grace ended";

  // The seat follows to key 3.
  const common::Object ack = Ask(seat, R"({"v":2,"op":"key","seat_key":")" + KeyText(3) + R"("})");
  EXPECT_TRUE(ack.getIf<bool>("ok").value_or(false)) << common::DumpJson(ack);
  EXPECT_EQ(ack.getString("op").value_or(""), "key");
  EXPECT_TRUE(HearsPublisher(seat, 5, true));
}

TEST_F(MediaRelaySeatServerTest, AKeyOnlyGoesForward) {
  hop_->SetLegacyAttach(false);
  hop_->SetKeyGraceForTest(0ms);
  const MediaRelayName name = NameOf("session-forward");
  RawSeat& seat = Open();
  ASSERT_TRUE(Seat(seat, MediaRelayNameText(name), KeyText(1)).getIf<bool>("ok").value_or(false));
  EXPECT_TRUE(Ask(seat, R"({"v":2,"op":"key","seat_key":")" + KeyText(2) + R"("})").getIf<bool>("ok").value_or(false));

  ASSERT_TRUE(hop_->AttachLocalSeat(name, Key(1), h_->peer_id_b, [](MediaDataFrame) {}));
  Publish(5);
  EXPECT_FALSE(HearsPublisher(seat, 5, true, 100)) << "the seat moved past key 1, and its grace is none";

  // Going back to key 1 is answered and changes nothing.
  EXPECT_TRUE(Ask(seat, R"({"v":2,"op":"key","seat_key":")" + KeyText(1) + R"("})").getIf<bool>("ok").value_or(false));
  EXPECT_FALSE(HearsPublisher(seat, 5, true, 100));
  // Nor for the relay's seat.
  ASSERT_EQ(hop_->RekeyLocal(name, Key(2)), MediaRelaySeatKeys::KeyResult::Moved);
  EXPECT_TRUE(HearsPublisher(seat, 5, true));
  EXPECT_EQ(hop_->RekeyLocal(name, Key(1)), MediaRelaySeatKeys::KeyResult::Past);

  // A key that does not read: refused, and the seat keeps its seat.
  EXPECT_EQ(Ask(seat, R"({"v":2,"op":"key","seat_key":"AAAA"})").getString("code").value_or(""), "bad_request");
  EXPECT_FALSE(IsClosed(seat));
  EXPECT_TRUE(seat.publishers.contains(5));
}

// A session opened while older seats are admitted links every seat to every other, older and keyed alike, and an older
// seat refused a `key` keeps its seat.
TEST_F(MediaRelaySeatServerTest, ALegacySessionLinksOlderAndKeyedSeats) {
  const std::string call_id = "call-legacy";
  ASSERT_TRUE(hop_->AttachLocal(call_id, h_->peer_id_b, [](MediaDataFrame) {}));
  RawSeat& seat = Open();
  ASSERT_TRUE(Seat(seat, MediaRelayNameText(NameOf(call_id)), KeyText(1)).getIf<bool>("ok").value_or(false));
  RawSeat& older = Open();
  ASSERT_TRUE(OlderSeat(older, call_id).getIf<bool>("ok").value_or(false));

  Publish(9);
  EXPECT_TRUE(HearsPublisher(seat, 9, true));
  EXPECT_TRUE(HearsPublisher(older, 9, true));

  const common::Object refused = Ask(older, R"({"v":1,"op":"key","seat_key":")" + KeyText(1) + R"("})");
  EXPECT_EQ(refused.getString("code").value_or(""), "bad_request") << common::DumpJson(refused);
  EXPECT_EQ(refused.getIf<int64_t>("v").value_or(0), 1);
  Publish(10);
  EXPECT_TRUE(HearsPublisher(older, 10, true)) << "it keeps its seat";
}

TEST_F(MediaRelaySeatServerTest, ASessionOpenedWithoutOlderSeatsRefusesThem) {
  hop_->SetLegacyAttach(false);
  const std::string call_id = "call-keyed";
  RawSeat& seat = Open();
  ASSERT_TRUE(Seat(seat, MediaRelayNameText(NameOf(call_id)), KeyText(1)).getIf<bool>("ok").value_or(false));

  // Older seats are not admitted here, nor anywhere new.
  for (const std::string& id : {call_id, std::string("call-new")}) {
    RawSeat& older = Open();
    const common::Object reply = OlderSeat(older, id);
    EXPECT_EQ(reply.getString("code").value_or(""), "refused") << id << " " << common::DumpJson(reply);
  }
  auto local = hop_->AttachLocal(call_id, h_->peer_id_b, [](MediaDataFrame) {});
  ASSERT_FALSE(static_cast<bool>(local));
  EXPECT_EQ(local.error().GetCode(), MediaRelayErr::HopRefused);

  // A session is read at its first seat: one opened while they were admitted keeps admitting them.
  hop_->SetLegacyAttach(true);
  RawSeat& first = Open();
  ASSERT_TRUE(OlderSeat(first, "call-mixed").getIf<bool>("ok").value_or(false));
  hop_->SetLegacyAttach(false);
  RawSeat& second = Open();
  EXPECT_TRUE(OlderSeat(second, "call-mixed").getIf<bool>("ok").value_or(false));
}

TEST_F(MediaRelaySeatServerTest, AThirdSeatOfAPeerReplacesItsOldest) {
  const std::string name = MediaRelayNameText(NameOf("session-room"));
  RawSeat& first = Open();
  ASSERT_TRUE(Seat(first, name, KeyText(1)).getIf<bool>("ok").value_or(false));
  RawSeat& second = Open();
  ASSERT_TRUE(Seat(second, name, KeyText(1)).getIf<bool>("ok").value_or(false));
  EXPECT_FALSE(IsClosed(first));
  RawSeat& third = Open();
  ASSERT_TRUE(Seat(third, name, KeyText(1)).getIf<bool>("ok").value_or(false));
  h_->PumpUntil([&] { return IsClosed(first); });
  EXPECT_TRUE(IsClosed(first));
  EXPECT_FALSE(IsClosed(second));
  EXPECT_FALSE(IsClosed(third));
}

// A key current for seats of P peers takes no further peer (`key_full`); another key still does, and the relay's own
// seat is never refused for room.
TEST_F(MediaRelaySeatServerTest, AKeyTakesSeatsOfAtMostPPeers) {
  hop_->SetLegacyAttach(false); // a session admitting older seats holds P seats in all
  hop_->SetPeersPerKeyForTest(1);
  const MediaRelayName name = NameOf("session-full");
  ASSERT_TRUE(hop_->AttachLocalSeat(name, Key(1), h_->peer_id_b, [](MediaDataFrame) {}));
  RawSeat& full = Open();
  const common::Object refused = Seat(full, MediaRelayNameText(name), KeyText(1));
  EXPECT_EQ(refused.getString("code").value_or(""), "key_full") << common::DumpJson(refused);
  EXPECT_EQ(MediaRelayErrFromCode(refused.getString("code").value_or("")), MediaRelayErr::KeyFull);
  RawSeat& other = Open();
  EXPECT_TRUE(Seat(other, MediaRelayNameText(name), KeyText(2)).getIf<bool>("ok").value_or(false));

  const MediaRelayName second = NameOf("session-full-2");
  RawSeat& seat = Open();
  ASSERT_TRUE(Seat(seat, MediaRelayNameText(second), KeyText(1)).getIf<bool>("ok").value_or(false));
  hop_->DetachLocal();
  EXPECT_TRUE(hop_->AttachLocalSeat(second, Key(1), h_->peer_id_b, [](MediaDataFrame) {}));
  EXPECT_TRUE(hop_->LocalSeatedAt(second, h_->peer_id_b));
}

// A name holds so many seats (4 × P); past that `attach` answers `busy`, and the seats it holds keep theirs. A session
// admitting older seats links every seat to every other, and holds P seats, as v1's did.
TEST_F(MediaRelaySeatServerTest, ANameHoldsAtMostItsSeats) {
  for (const bool legacy : {false, true}) {
    SCOPED_TRACE(legacy ? "admitting older seats: P" : "keyed: 4 x P");
    hop_->SetLegacyAttach(legacy);
    if (legacy) {
      hop_->SetSeatsPerNameForTest(kMediaRelaySeatsPerName);
      hop_->SetPeersPerKeyForTest(2);
    } else {
      hop_->SetSeatsPerNameForTest(2);
    }
    const MediaRelayName name = NameOf(legacy ? "session-busy-legacy" : "session-busy");
    hop_->DetachLocal();
    ASSERT_TRUE(hop_->AttachLocalSeat(name, Key(1), h_->peer_id_b, [](MediaDataFrame) {}));
    RawSeat& seated = Open();
    ASSERT_TRUE(Seat(seated, MediaRelayNameText(name), KeyText(1)).getIf<bool>("ok").value_or(false));
    RawSeat& late = Open(); // the peer's second seat: no replacement, so it counts
    const common::Object refused = Seat(late, MediaRelayNameText(name), KeyText(1));
    EXPECT_EQ(refused.getString("code").value_or(""), "busy") << common::DumpJson(refused);
    EXPECT_FALSE(IsClosed(seated));
    EXPECT_TRUE(hop_->LocalSeatedAt(name, h_->peer_id_b));
  }
}

// A session keeps the setting it read at its first seat only until it is empty: a seat that finds it empty, within
// the empty grace, reads the setting again (MEDIA_FRAMES § A session).
TEST_F(MediaRelaySeatServerTest, AnEmptySessionReadsTheSettingAgain) {
  const auto leave = [&](RawSeat& seat) {
    seat.session->CloseQuiet();
    h_->PumpUntil([&] { return hop_->RuntimeStats().active_participants == 0; });
    ASSERT_EQ(hop_->RuntimeStats().active_participants, 0u);
  };
  // Opened admitting older seats, emptied, then the operator turns the setting off: an older seat is refused.
  RawSeat& first = Open();
  ASSERT_TRUE(OlderSeat(first, "call-emptied").getIf<bool>("ok").value_or(false));
  leave(first);
  hop_->SetLegacyAttach(false);
  RawSeat& refused = Open();
  EXPECT_EQ(OlderSeat(refused, "call-emptied").getString("code").value_or(""), "refused");

  // Opened without them, emptied, the setting back on: an older seat is admitted.
  RawSeat& keyed = Open();
  ASSERT_TRUE(Seat(keyed, MediaRelayNameText(NameOf("call-reopened")), KeyText(1)).getIf<bool>("ok").value_or(false));
  leave(keyed);
  hop_->SetLegacyAttach(true);
  RawSeat& admitted = Open();
  EXPECT_TRUE(OlderSeat(admitted, "call-reopened").getIf<bool>("ok").value_or(false));
}

// Each link change from a key re-reads every pair of the session's seats for `publishers`: a seat sending keys back to
// back gets one such sync per spacing, the rest at the io tick once it passed.
TEST_F(MediaRelaySeatServerTest, KeysBackToBackSyncOncePerSpacing) {
  hop_->SetLegacyAttach(false);
  hop_->SetKeyGraceForTest(0ms);
  hop_->SetPublishersSyncSpacingForTest(10s);
  const MediaRelayName name = NameOf("session-spacing");
  ASSERT_TRUE(hop_->AttachLocalSeat(name, Key(2), h_->peer_id_b, [](MediaDataFrame) {}));
  Publish(5);
  RawSeat& seat = Open();
  ASSERT_TRUE(Seat(seat, MediaRelayNameText(name), KeyText(1)).getIf<bool>("ok").value_or(false));
  EXPECT_FALSE(HearsPublisher(seat, 5, true, 100));

  // The first change is told at once; the next, inside the spacing, waits.
  EXPECT_TRUE(Ask(seat, R"({"v":2,"op":"key","seat_key":")" + KeyText(2) + R"("})").getIf<bool>("ok").value_or(false));
  EXPECT_TRUE(HearsPublisher(seat, 5, true));
  EXPECT_TRUE(Ask(seat, R"({"v":2,"op":"key","seat_key":")" + KeyText(3) + R"("})").getIf<bool>("ok").value_or(false));
  EXPECT_TRUE(HearsPublisher(seat, 5, false, 100)) << "unlinked, still told at the spacing's end";

  hop_->SetPublishersSyncSpacingForTest(0ms); // the spacing passed: the tick tells it
  EXPECT_FALSE(HearsPublisher(seat, 5, false));
}

} // namespace
} // namespace pp::mesh
