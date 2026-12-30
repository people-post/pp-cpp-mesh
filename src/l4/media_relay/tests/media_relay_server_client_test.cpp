#include "amp/testing/LinkFaults.h"
#include "mesh/l4/media_relay/MediaRelayLogic.h"
#include "mesh/l4/media_relay/client/MediaRelayClientCoordinator.h"
#include "mesh/l4/media_relay/serve/MediaRelayServer.h"
#include "mesh/l4/shared/L4ProtocolIds.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"
#include "mesh/testing/mesh_test_harness.h"
#include "mesh/types/RelayScope.h"
#include "mesh/types/ServiceLoad.h"

#include <gtest/gtest.h>

#include <map>
#include <vector>
#include <mutex>
#include "common/ValueJson.h"
#include "common/metrics/MetricsRegistry.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <optional>
#include <string>
#include <thread>

namespace pp::mesh {
namespace {

class MediaRelayServerClientTest : public ::testing::Test {
protected:
  void SetUp() override {
    auto created = pp::mesh::test::AmpMeshHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
    harness_ = std::move(*created);
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("hop", harness_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_b->RegisterEndpoint("client", harness_->ma_a)));

    hop_ = std::make_unique<MediaRelayServer>(*harness_->runtime_b);
    // The hop node's own client (local hop): joins hop_'s sessions without dialing itself.
    hop_client_ = std::make_unique<MediaRelayClientCoordinator>(*harness_->runtime_b, hop_.get());
    client_ = std::make_unique<MediaRelayClientCoordinator>(*harness_->runtime_a);
    hop_->Start();
    hop_client_->Start();
    client_->Start();
  }

  void TearDown() override {
    if (client_) {
      client_->Stop();
    }
    if (hop_client_) {
      hop_client_->Stop();
    }
    if (hop_) {
      hop_->Stop();
    }
    client_.reset();
    hop_client_.reset();
    hop_.reset();
    harness_.reset();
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

    void PumpUntilDone(pp::mesh::test::AmpMeshHarness& harness, const size_t max_rounds = 800) {
      harness.PumpUntil([this] { return done.load(std::memory_order_acquire); }, max_rounds);
      ASSERT_TRUE(done.load(std::memory_order_acquire)) << "media-relay completion timed out";
    }
  };

  /**
   * The guest (client_) attached to the hop's call `call_id`, its quote asking for data channels when `data`, and the
   * hop's own client in it too: each records the frames it gets. The quote the guest got back.
   */
  std::optional<MediaRelayQuote> AttachGuestAndHop(const std::string& call_id, const bool data,
                                                   std::function<void(MediaDataFrame)> at_guest,
                                                   std::function<void(MediaDataFrame)> at_hop,
                                                   const bool publishers = false) {
    MediaRelayQuoteRequest req;
    req.session_id = call_id;
    req.participants = 2;
    req.data = data;
    req.publishers = publishers;
    Wait<MediaRelayQuote> quote_wait;
    if (!client_->StartQuote("hop", req, quote_wait.Fn(), 8000)) {
      return std::nullopt;
    }
    quote_wait.PumpUntilDone(*harness_);
    if (!quote_wait.result) {
      return std::nullopt;
    }
    Wait<MediaRelayAttachResult> attach_wait;
    if (!client_->StartAttach("hop", quote_wait.result->quote_id, call_id, call_id, std::move(at_guest),
                              attach_wait.Fn(), 8000)) {
      return std::nullopt;
    }
    attach_wait.PumpUntilDone(*harness_);
    if (!attach_wait.result) {
      return std::nullopt;
    }
    client_->StartClientFrameReader();
    harness_->PumpUntil([&] { return hop_->RuntimeStats().data_lane_participants == 1; }, 800);
    if (!hop_client_->AttachAsLocalHop(call_id, std::move(at_hop))) {
      return std::nullopt;
    }
    return *quote_wait.result;
  }

  /** A data frame of `stream` on data channel `number`, its seq `seq`. */
  static MediaDataFrame DataFrame(const uint32_t stream, const uint8_t number, const uint32_t seq) {
    MediaDataFrame frame;
    frame.stream_id = stream;
    frame.channel_id = DataChannel(number);
    frame.channel_type = MediaChannelTypeFor(frame.channel_id);
    frame.seq = seq;
    frame.payload.assign(40, static_cast<uint8_t>(seq));
    return frame;
  }

  /** The guest (client_) attached to `call_id` alone, its quote offering data channels and `publishers` as said. */
  std::optional<MediaRelayQuote> AttachGuest(
      const std::string& call_id, const bool publishers,
      std::function<void(MediaDataFrame)> at_guest = [](MediaDataFrame) {}) {
    MediaRelayQuoteRequest req;
    req.session_id = call_id;
    req.participants = 2;
    req.data = true;
    req.publishers = publishers;
    Wait<MediaRelayQuote> quote_wait;
    if (!client_->StartQuote("hop", req, quote_wait.Fn(), 8000)) {
      return std::nullopt;
    }
    quote_wait.PumpUntilDone(*harness_);
    if (!quote_wait.result) {
      return std::nullopt;
    }
    Wait<MediaRelayAttachResult> attach_wait;
    if (!client_->StartAttach("hop", quote_wait.result->quote_id, call_id, call_id, std::move(at_guest),
                              attach_wait.Fn(), 8000)) {
      return std::nullopt;
    }
    attach_wait.PumpUntilDone(*harness_);
    if (!attach_wait.result) {
      return std::nullopt;
    }
    client_->StartClientFrameReader();
    harness_->PumpUntil([&] { return hop_->RuntimeStats().data_lane_participants == 1; }, 800);
    return *quote_wait.result;
  }

  /** What a client was told of the session's publishers, in order: +id joined, -id left. */
  struct PublisherLog {
    std::mutex mu;
    std::vector<int64_t> events;
    std::function<void(uint32_t, bool)> Fn() {
      return [this](const uint32_t stream_id, const bool joined) {
        std::lock_guard lock(mu);
        events.push_back(joined ? int64_t{stream_id} : -int64_t{stream_id});
      };
    }
    std::vector<int64_t> Events() {
      std::lock_guard lock(mu);
      return events;
    }
  };

  void PumpRounds(const int rounds) {
    for (int i = 0; i < rounds; ++i) {
      harness_->PumpBoth();
    }
  }

  std::unique_ptr<pp::mesh::test::AmpMeshHarness> harness_;
  std::unique_ptr<MediaRelayServer> hop_;
  std::unique_ptr<MediaRelayClientCoordinator> hop_client_;
  std::unique_ptr<MediaRelayClientCoordinator> client_;
};

TEST_F(MediaRelayServerClientTest, QuoteRoundTrip) {
  MediaRelayQuoteRequest req;
  req.session_id = "call-amp-quote";
  req.participants = 2;

  Wait<MediaRelayQuote> wait;
  auto id = client_->StartQuote("hop", req, wait.Fn(), 8000);
  ASSERT_TRUE(id);
  wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(wait.result) << wait.result.error().message;
  EXPECT_TRUE(wait.result->ok);
  EXPECT_FALSE(wait.result->quote_id.empty());
  EXPECT_EQ(wait.result->pricing_mode, "volunteer");
}

TEST_F(MediaRelayServerClientTest, TheServeHookIsToldOfEachChangeOnly) {
  std::atomic<int> told{0};
  hop_->SetOnServeChanged([&told]() { told.fetch_add(1); });
  ASSERT_TRUE(hop_->ServeInbound());
  hop_->SetServeInbound(false);
  hop_->SetServeInbound(false); // the value it has: nothing to tell
  hop_->SetServeInbound(true);
  harness_->PumpUntil([&told] { return told.load() >= 2; }, 200);
  for (int round = 0; round < 20; ++round) {
    harness_->PumpBoth(); // a third call, were one posted, runs here
  }
  EXPECT_EQ(told.load(), 2) << "off, then on: two changes";
  hop_->SetServeInbound(true);
  for (int round = 0; round < 20; ++round) {
    harness_->PumpBoth();
  }
  EXPECT_EQ(told.load(), 2) << "on again: no change";
}

TEST_F(MediaRelayServerClientTest, AcceptAndAttachRoundTrip) {
  MediaRelayQuoteRequest req;
  req.session_id = "call-amp-attach";

  Wait<MediaRelayQuote> quote_wait;
  auto qid = client_->StartQuote("hop", req, quote_wait.Fn(), 8000);
  ASSERT_TRUE(qid);
  quote_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(quote_wait.result) << quote_wait.result.error().message;
  ASSERT_TRUE(quote_wait.result->ok);

  Wait<MediaRelayAttachResult> attach_wait;
  auto aid = client_->StartAttach("hop", quote_wait.result->quote_id, req.session_id, req.session_id, {},
                                  attach_wait.Fn(), 8000);
  ASSERT_TRUE(aid);
  attach_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(attach_wait.result) << attach_wait.result.error().message;
  EXPECT_TRUE(attach_wait.result->ok);
  EXPECT_FALSE(attach_wait.result->session_token.empty());
  EXPECT_TRUE(client_->IsAttached());
  // Call details on a hop: the figures of the association to the relay.
  const MediaRelayClientHealth health = client_->HealthSnapshot();
  EXPECT_TRUE(health.attached);
  EXPECT_TRUE(health.link_available);
  EXPECT_GT(health.reliable_sent, 0u);
}

// A raw control channel to the hop — what anyone who learned a call id could open. An attach
// that skips this channel's accept, or carries a token other than the one its accept issued, is refused.
TEST_F(MediaRelayServerClientTest, AnAttachNeedsTheTokenThisChannelsAcceptIssued) {
  auto open_raw = [&](std::vector<std::string>& replies, std::mutex& mu) {
    std::optional<uint32_t> channel;
    harness_->runtime_a->OpenChannel("hop", kMediaRelayProtocolId, pp::amp::MediaRelayClientChannelPolicy(),
                                     [&](const pp::amp::ChannelRoe& ch) {
                                       if (ch.isOk()) {
                                         channel = ch.value();
                                       }
                                     });
    harness_->PumpUntil([&] {
      return channel.has_value() &&
             harness_->runtime_a->GetChannelState(harness_->runtime_a->SnapshotByDialKey("hop").handle, *channel) ==
                 pp::amp::ChannelState::Open;
    });
    EXPECT_TRUE(channel.has_value());
    return harness_->runtime_a->BindChannel("hop", channel.value_or(0), pp::amp::MediaRelayClientChannelPolicy(),
                                            [&](Roe<std::vector<uint8_t>> body) {
                                              if (body) {
                                                std::lock_guard lock(mu);
                                                replies.emplace_back(body->begin(), body->end());
                                              }
                                              return true;
                                            });
  };
  auto send = [](const std::shared_ptr<pp::amp::ChannelSession>& session, const std::string& json) {
    return static_cast<bool>(session->Send(std::vector<uint8_t>(json.begin(), json.end())));
  };

  { // No quote, no accept: an attach naming a call and a guessed token.
    std::mutex mu;
    std::vector<std::string> replies;
    auto session = open_raw(replies, mu);
    ASSERT_NE(session, nullptr);
    ASSERT_TRUE(send(session, R"({"v":1,"op":"attach","session_token":"s1","call_id":"call-x","auth":"call-x"})"));
    harness_->PumpUntil([&] {
      std::lock_guard lock(mu);
      return !replies.empty();
    });
    std::lock_guard lock(mu);
    ASSERT_FALSE(replies.empty());
    EXPECT_EQ(replies.front().find(R"("ok":true)"), std::string::npos) << replies.front();
  }
  { // Quote and accept, then attach with another token.
    std::mutex mu;
    std::vector<std::string> replies;
    auto session = open_raw(replies, mu);
    ASSERT_NE(session, nullptr);
    ASSERT_TRUE(send(session, R"({"v":1,"op":"quote","call_id":"call-y","participants":2})"));
    harness_->PumpUntil([&] {
      std::lock_guard lock(mu);
      return !replies.empty();
    });
    std::string quote_id;
    {
      std::lock_guard lock(mu);
      ASSERT_FALSE(replies.empty());
      auto quote = common::TryParseObject(replies.back());
      ASSERT_TRUE(quote.has_value()) << replies.back();
      quote_id = quote->getString("quote_id").value_or("");
    }
    ASSERT_FALSE(quote_id.empty());
    ASSERT_TRUE(send(session, R"({"v":1,"op":"accept","quote_id":")" + quote_id + R"("})"));
    harness_->PumpUntil([&] {
      std::lock_guard lock(mu);
      return replies.size() >= 2;
    });
    {
      std::lock_guard lock(mu);
      ASSERT_GE(replies.size(), 2u);
      auto accept = common::TryParseObject(replies.back());
      ASSERT_TRUE(accept.has_value());
      EXPECT_EQ(accept->getString("session_token").value_or("").rfind("s-", 0), 0u) << "an unguessable token";
    }
    ASSERT_TRUE(send(session, R"({"v":1,"op":"attach","session_token":"s-guess","call_id":"call-y","auth":"call-y"})"));
    harness_->PumpUntil([&] {
      std::lock_guard lock(mu);
      return replies.size() >= 3;
    });
    std::lock_guard lock(mu);
    ASSERT_GE(replies.size(), 3u);
    EXPECT_EQ(replies.back().find(R"("ok":true)"), std::string::npos) << replies.back();
  }
}

TEST_F(MediaRelayServerClientTest, AdmitRefusesStrangerOnQuote) {
  MediaRelayAdmissionPolicy policy;
  policy.serve_scope_mask = kRelayScopeLinkSiteSocial;
  policy.contact_peer_ids = {"not-the-client"};
  hop_->SetAdmissionPolicy(std::move(policy));

  MediaRelayQuoteRequest req;
  req.session_id = "call-stranger";
  Wait<MediaRelayQuote> wait;
  auto id = client_->StartQuote("hop", req, wait.Fn(), 5000);
  ASSERT_TRUE(id);
  wait.PumpUntilDone(*harness_);
  ASSERT_FALSE(wait.result);
  EXPECT_EQ(wait.result.error().GetCode(), MediaRelayErr::HopRefused) << wait.result.error().message;
}

// Shutdown order (MeshHost::Stop): L4 servers are freed before Amp tears down their channels. A
// relay channel still mid-handshake then ends after the server is gone, and its closed callback
// must not reach the freed server (heap-use-after-free under ASan before it was bound to the
// server's lifetime token).
TEST_F(MediaRelayServerClientTest, ChannelEndingAfterTheServerIsFreedDoesNotTouchIt) {
  std::optional<uint32_t> channel;
  harness_->runtime_a->OpenChannel("hop", kMediaRelayProtocolId, pp::amp::MediaRelayClientChannelPolicy(),
                                   [&](const pp::amp::ChannelRoe& ch) {
                                     if (ch.isOk()) {
                                       channel = ch.value();
                                     }
                                   });
  harness_->PumpUntil([&] {
    return channel && harness_->runtime_a->GetChannelState(harness_->runtime_a->SnapshotByDialKey("hop").handle,
                                                           *channel) == pp::amp::ChannelState::Open;
  });
  ASSERT_TRUE(channel.has_value());

  hop_client_->Stop(); // holds the server (local hop)
  hop_client_.reset();
  hop_->Stop();
  hop_.reset(); // the hop's inbound channel is still bound, mid-handshake

  const pp::amp::LinkHandle link = harness_->runtime_a->SnapshotByDialKey("hop").handle;
  ASSERT_TRUE(link.valid());
  ASSERT_TRUE(static_cast<bool>(pp::amp::testing::CloseChannelFromBelow(*harness_->runtime_a, link, *channel)));
  for (int i = 0; i < 50; ++i) {
    harness_->PumpBoth(); // the hop sees the CLOSE: its closed callback runs
  }
}

TEST_F(MediaRelayServerClientTest, LocalHopFanoutRoundTrip) {
  // Ownership canary (A027): adopt into client_ then Send (Subscribe) must work.
  const std::string call_id = "call-amp-fanout";
  MediaRelayQuoteRequest req;
  req.session_id = call_id;
  req.participants = 2;

  Wait<MediaRelayQuote> quote_wait;
  ASSERT_TRUE(client_->StartQuote("hop", req, quote_wait.Fn(), 8000));
  quote_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(quote_wait.result);

  std::atomic<int> guest_frames{0};
  Wait<MediaRelayAttachResult> attach_wait;
  ASSERT_TRUE(client_->StartAttach(
      "hop", quote_wait.result->quote_id, call_id, call_id,
      [&guest_frames](MediaDataFrame) { guest_frames.fetch_add(1); }, attach_wait.Fn(), 8000));
  attach_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(attach_wait.result);

  client_->StartClientFrameReader();

  std::atomic<int> local_frames{0};
  auto local = hop_client_->AttachAsLocalHop(call_id, [&local_frames](MediaDataFrame) { local_frames.fetch_add(1); });
  ASSERT_TRUE(local);

  ASSERT_TRUE(client_->Subscribe(7, 0));
  ASSERT_TRUE(hop_client_->Subscribe(7, 0));
  ASSERT_TRUE(hop_client_->Subscribe(8, 0));
  // Host fan-out applies subscriptions only after the wire JSON is pumped.
  for (int i = 0; i < 40; ++i) {
    harness_->PumpBoth();
  }

  MediaDataFrame uplink;
  uplink.stream_id = 7;
  uplink.channel_id = 0;
  uplink.payload = {1, 2, 3};
  ASSERT_TRUE(hop_client_->SendFrame(uplink));

  harness_->PumpUntil([&] { return guest_frames.load() >= 1; }, 800);
  EXPECT_GE(guest_frames.load(), 1);

  MediaDataFrame downlink;
  downlink.stream_id = 8;
  downlink.channel_id = 0;
  downlink.payload = {4, 5, 6};
  ASSERT_TRUE(client_->SendFrame(downlink));

  harness_->PumpUntil([&] { return local_frames.load() >= 1; }, 800);
  EXPECT_GE(local_frames.load(), 1);
  // This node's own media, out to the guest and in from it, is not relaying for others.
  EXPECT_EQ(hop_->RuntimeStats().bytes_relayed, 0u);
  // One session began (the guest's attach and the local hop share the call's), whatever relaying it did.
  EXPECT_EQ(hop_->RuntimeStats().sessions_started_total, 1u);

  client_->Detach();
  hop_client_->Detach();
}

// A stream that one side no longer wants (its publisher left the call) stops coming: the remote
// client's unsubscribe reaches the relay, the local hop's takes effect at once, and a second one is a no-op.
TEST_F(MediaRelayServerClientTest, AnUnsubscribedStreamStopsComing) {
  const std::string call_id = "call-unsubscribe";
  MediaRelayQuoteRequest req;
  req.session_id = call_id;
  req.participants = 2;
  Wait<MediaRelayQuote> quote_wait;
  ASSERT_TRUE(client_->StartQuote("hop", req, quote_wait.Fn(), 8000));
  quote_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(quote_wait.result);

  std::atomic<int> guest_frames{0};
  Wait<MediaRelayAttachResult> attach_wait;
  ASSERT_TRUE(client_->StartAttach(
      "hop", quote_wait.result->quote_id, call_id, call_id,
      [&guest_frames](MediaDataFrame) { guest_frames.fetch_add(1); }, attach_wait.Fn(), 8000));
  attach_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(attach_wait.result);
  client_->StartClientFrameReader();
  std::atomic<int> local_frames{0};
  ASSERT_TRUE(hop_client_->AttachAsLocalHop(call_id, [&local_frames](MediaDataFrame) { local_frames.fetch_add(1); }));

  ASSERT_TRUE(client_->Subscribe(7, 0));
  ASSERT_TRUE(hop_client_->Subscribe(8, 0));
  for (int i = 0; i < 40; ++i) {
    harness_->PumpBoth();
  }
  const auto send = [&](MediaRelayClientCoordinator& from, uint32_t stream_id) {
    MediaDataFrame frame;
    frame.stream_id = stream_id;
    frame.channel_id = 0;
    frame.payload = {1, 2, 3};
    ASSERT_TRUE(from.SendFrame(frame));
  };
  send(*hop_client_, 7);
  send(*client_, 8);
  harness_->PumpUntil([&] { return guest_frames.load() >= 1 && local_frames.load() >= 1; }, 800);
  ASSERT_EQ(guest_frames.load(), 1);
  ASSERT_EQ(local_frames.load(), 1);

  ASSERT_TRUE(client_->Unsubscribe(7, 0));
  ASSERT_TRUE(hop_client_->Unsubscribe(8, 0));
  EXPECT_TRUE(client_->Unsubscribe(7, 0)) << "not subscribed any more: nothing to do";
  EXPECT_TRUE(client_->Unsubscribe(9, 0)) << "never subscribed: nothing to do";
  for (int i = 0; i < 40; ++i) {
    harness_->PumpBoth();
  }
  send(*hop_client_, 7);
  send(*client_, 8);
  for (int i = 0; i < 80; ++i) {
    harness_->PumpBoth();
  }
  EXPECT_EQ(guest_frames.load(), 1) << "the remote client's unsubscribe reached the relay";
  EXPECT_EQ(local_frames.load(), 1) << "the local hop's unsubscribe took effect";

  ASSERT_TRUE(client_->Subscribe(7, 0)) << "and it can be taken again";
  for (int i = 0; i < 40; ++i) {
    harness_->PumpBoth();
  }
  send(*hop_client_, 7);
  harness_->PumpUntil([&] { return guest_frames.load() >= 2; }, 800);
  EXPECT_EQ(guest_frames.load(), 2);

  client_->Detach();
  hop_client_->Detach();
}

// A participant's media takes its own best-effort data lane to the hop, both
// ways; the control channel keeps the control (a reliable lane filled a phone's
// thin uplink with acks and resends, and stalled every stream on a loss).
TEST_F(MediaRelayServerClientTest, MediaTakesTheDataLaneBothWays) {
  const std::string call_id = "call-data-lane";
  MediaRelayQuoteRequest req;
  req.session_id = call_id;
  req.participants = 2;
  Wait<MediaRelayQuote> quote_wait;
  ASSERT_TRUE(client_->StartQuote("hop", req, quote_wait.Fn(), 8000));
  quote_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(quote_wait.result);

  std::atomic<int> guest_frames{0};
  Wait<MediaRelayAttachResult> attach_wait;
  ASSERT_TRUE(client_->StartAttach(
      "hop", quote_wait.result->quote_id, call_id, call_id,
      [&guest_frames](MediaDataFrame) { guest_frames.fetch_add(1); }, attach_wait.Fn(), 8000));
  attach_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(attach_wait.result);
  client_->StartClientFrameReader();

  harness_->PumpUntil([&] { return client_->HealthSnapshot().data_lane; }, 800);
  ASSERT_TRUE(client_->HealthSnapshot().data_lane) << "the client never opened its data lane";
  // What its media may take on the link to the hop (pp-specs traffic-classes TC006): clear, so no limit.
  const auto budget = client_->SendBudget();
  ASSERT_TRUE(budget.has_value());
  EXPECT_FALSE(budget->congested);
  harness_->PumpUntil([&] { return hop_->RuntimeStats().data_lane_participants == 1; }, 800);
  EXPECT_EQ(hop_->RuntimeStats().data_lane_participants, 1u) << "the hop never bound it to the participant";

  std::atomic<int> local_frames{0};
  std::vector<uint8_t> local_payload; // the hop forwards remote frames header-decoded; its own participant gets it all
  ASSERT_TRUE(hop_client_->AttachAsLocalHop(call_id, [&](MediaDataFrame frame) {
    local_payload = frame.payload;
    local_frames.fetch_add(1);
  }));
  ASSERT_TRUE(client_->Subscribe(7, 0));
  ASSERT_TRUE(hop_client_->Subscribe(8, 0));
  for (int i = 0; i < 40; ++i) {
    harness_->PumpBoth();
  }

  MediaDataFrame from_guest;
  from_guest.stream_id = 8;
  from_guest.payload = {4, 5, 6};
  ASSERT_TRUE(client_->SendFrame(from_guest));
  harness_->PumpUntil([&] { return local_frames.load() >= 1; }, 800);
  EXPECT_GE(local_frames.load(), 1) << "the guest's media on its data lane did "
                                       "not reach the hop's participant";
  EXPECT_EQ(local_payload, (std::vector<uint8_t>{4, 5, 6})) << "with its payload";

  MediaDataFrame to_guest;
  to_guest.stream_id = 7;
  to_guest.payload = {1, 2, 3};
  ASSERT_TRUE(hop_client_->SendFrame(to_guest));
  harness_->PumpUntil([&] { return guest_frames.load() >= 1; }, 800);
  EXPECT_GE(guest_frames.load(), 1) << "the hop's fan-out on the guest's data lane did not reach it";

  client_->Detach();
  hop_client_->Detach();
  harness_->PumpUntil([&] { return hop_->RuntimeStats().data_lane_participants == 0; }, 800);
  EXPECT_EQ(hop_->RuntimeStats().data_lane_participants, 0u);
  EXPECT_FALSE(client_->SendBudget().has_value()) << "detached: no hop to send to";
}

// pp-specs traffic-classes TC008: a subscriber behind a congested link gets one level of a stream's video — the
// lowest it asked for. Here the hop's uplink is a 30 kB/s bottleneck and the guest asked for two levels at ~60 kB/s:
// once the hop's controller sees the queue, the hop stops sending the higher level and the lower one keeps coming.
TEST_F(MediaRelayServerClientTest, ACongestedSubscriberGetsTheLowestVideoLevelOnly) {
  const std::string call_id = "call-congested";
  MediaRelayQuoteRequest req;
  req.session_id = call_id;
  req.participants = 2;
  Wait<MediaRelayQuote> quote_wait;
  ASSERT_TRUE(client_->StartQuote("hop", req, quote_wait.Fn(), 8000));
  quote_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(quote_wait.result);
  std::mutex mu;
  std::map<uint16_t, int> by_channel;
  Wait<MediaRelayAttachResult> attach_wait;
  ASSERT_TRUE(client_->StartAttach(
      "hop", quote_wait.result->quote_id, call_id, call_id,
      [&](MediaDataFrame frame) {
        std::lock_guard lock(mu);
        ++by_channel[frame.channel_id];
      },
      attach_wait.Fn(), 8000));
  attach_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(attach_wait.result);
  client_->StartClientFrameReader();
  harness_->PumpUntil([&] { return hop_->RuntimeStats().data_lane_participants == 1; }, 800);
  ASSERT_TRUE(hop_client_->AttachAsLocalHop(call_id, [](MediaDataFrame) {}));
  ASSERT_TRUE(client_->Subscribe(7, VideoChannel(1)));
  ASSERT_TRUE(client_->Subscribe(7, VideoChannel(2)));
  for (int i = 0; i < 40; ++i) {
    harness_->PumpBoth();
  }
  harness_->hub->SetClock(harness_->clock);
  harness_->io_b->SetBottleneck(30'000, 30'000); // the hop's uplink: 30 kB/s, a second of queue
  auto& dropped_congested = pp::MetricsRegistry::Global().Counter(
      "pp_media_relay_dropped_frames_total", "Media relay frames dropped, by reason.", {{"reason", "congested"}});
  const uint64_t dropped_before = dropped_congested.Value();
  uint32_t seq = 0;
  const auto send = [&](const uint8_t level) {
    MediaDataFrame frame;
    frame.stream_id = 7;
    frame.channel_id = VideoChannel(level);
    frame.channel_type = MediaChannelType::LatestLossy;
    frame.seq = ++seq;
    frame.mark = true;
    frame.payload.assign(300, 0x5a);
    ASSERT_TRUE(hop_client_->SendFrame(frame));
  };
  constexpr int kTicks = 800; // 8 s: two 300 B frames every 10 ms, ~60 kB/s
  std::map<uint16_t, int> last_seconds;
  for (int t = 0; t < kTicks; ++t) {
    send(1);
    send(2);
    harness_->PumpBoth();
    harness_->clock->Advance(10);
    if (t == 600) {
      std::lock_guard lock(mu);
      last_seconds = by_channel; // what had come by the 6th second
    }
  }
  // The relay itself holds the higher level back (the link would lose it anyway, after it waited): nearly every
  // frame of it, and none of the lowest.
  const uint64_t dropped = dropped_congested.Value() - dropped_before;
  EXPECT_GT(dropped, uint64_t{kTicks * 3 / 4}) << "the higher level is not sent once the link is congested";
  EXPECT_LE(dropped, uint64_t{kTicks}) << "only the higher level is held back";
  std::lock_guard lock(mu);
  EXPECT_GT(by_channel[VideoChannel(1)] - last_seconds[VideoChannel(1)], 20) << "the lowest level keeps coming";
}

// The data track (pp-specs traffic-classes TC009): a relay carries a participant's data channels only when its quote
// asked and the relay said `data: true`; a guest that did not ask has its data frames dropped at ingest.
TEST_F(MediaRelayServerClientTest, DataChannelsAreCarriedOnlyWhenTheQuoteAgreed) {
  for (const bool data : {false, true}) {
    if (data) {
      TearDown(); // a fresh hop and clients for the second case
      SetUp();
    }
    const std::string call_id = data ? "call-data-yes" : "call-data-no";
    std::mutex mu;
    std::vector<uint32_t> at_hop;
    const auto quote = AttachGuestAndHop(
        call_id, data, [](MediaDataFrame) {},
        [&](MediaDataFrame frame) {
          std::lock_guard lock(mu);
          if (IsDataChannel(frame.channel_id)) {
            at_hop.push_back(frame.seq);
          }
        });
    ASSERT_TRUE(quote.has_value());
    EXPECT_EQ(quote->data, data) << "the relay says it carries data only when asked";
    ASSERT_TRUE(hop_client_->Subscribe(9, DataChannel(3)));
    for (uint32_t seq = 1; seq <= 3; ++seq) {
      ASSERT_TRUE(client_->SendFrame(DataFrame(9, 3, seq)));
    }
    for (int i = 0; i < 40; ++i) {
      harness_->PumpBoth();
    }
    std::lock_guard lock(mu);
    EXPECT_EQ(at_hop, data ? std::vector<uint32_t>({1, 2, 3}) : std::vector<uint32_t>{}) << "data=" << data;
  }
}

// A subscriber's repair (TC009): what the relay still holds it sends again to that subscriber; the rest it asks of
// the publisher, which is told the seqs. Here the publisher is the hop's own participant, the subscriber the guest.
TEST_F(MediaRelayServerClientTest, ARepairIsAnsweredFromTheWindowAndTheRestAskedOfThePublisher) {
  std::mutex mu;
  std::vector<uint32_t> at_guest;
  const auto quote = AttachGuestAndHop(
      "call-repair-local", /*data=*/true,
      [&](MediaDataFrame frame) {
        std::lock_guard lock(mu);
        if (IsDataChannel(frame.channel_id)) {
          at_guest.push_back(frame.seq);
        }
      },
      [](MediaDataFrame) {});
  ASSERT_TRUE(quote.has_value());
  std::vector<uint32_t> asked_of_hop;
  hop_client_->SetRepairHandler([&](const uint16_t channel, std::vector<uint32_t> seqs) {
    std::lock_guard lock(mu);
    EXPECT_EQ(channel, DataChannel(2));
    asked_of_hop.insert(asked_of_hop.end(), seqs.begin(), seqs.end());
  });
  ASSERT_TRUE(client_->Subscribe(5, DataChannel(2)));
  for (int i = 0; i < 20; ++i) {
    harness_->PumpBoth();
  }
  for (const uint32_t seq : {1u, 2u, 4u}) { // 3 never sent: the relay never held it
    ASSERT_TRUE(hop_client_->SendFrame(DataFrame(5, 2, seq)));
  }
  harness_->PumpUntil(
      [&] {
        std::lock_guard lock(mu);
        return at_guest.size() >= 3;
      },
      400);
  ASSERT_TRUE(client_->RequestRepair(5, DataChannel(2), {2, 3}));
  harness_->PumpUntil(
      [&] {
        std::lock_guard lock(mu);
        return at_guest.size() >= 4 && !asked_of_hop.empty();
      },
      400);
  std::lock_guard lock(mu);
  EXPECT_EQ(at_guest, (std::vector<uint32_t>{1, 2, 4, 2})) << "2 again, from the window";
  EXPECT_EQ(asked_of_hop, std::vector<uint32_t>{3}) << "3 asked of the publisher";
}

// The other way: the guest publishes; the hop's own participant asks for a frame the relay never held, and the
// relay asks the guest for it on its control channel (the `repair` op).
TEST_F(MediaRelayServerClientTest, ARepairTheRelayCannotAnswerReachesARemotePublisher) {
  std::mutex mu;
  std::vector<uint32_t> at_hop;
  const auto quote = AttachGuestAndHop(
      "call-repair-remote", /*data=*/true, [](MediaDataFrame) {},
      [&](MediaDataFrame frame) {
        std::lock_guard lock(mu);
        if (IsDataChannel(frame.channel_id)) {
          at_hop.push_back(frame.seq);
        }
      });
  ASSERT_TRUE(quote.has_value());
  std::vector<uint32_t> asked_of_guest;
  client_->SetRepairHandler([&](const uint16_t channel, std::vector<uint32_t> seqs) {
    std::lock_guard lock(mu);
    EXPECT_EQ(channel, DataChannel(0));
    asked_of_guest.insert(asked_of_guest.end(), seqs.begin(), seqs.end());
  });
  ASSERT_TRUE(hop_client_->Subscribe(8, DataChannel(0)));
  ASSERT_TRUE(client_->SendFrame(DataFrame(8, 0, 1)));
  ASSERT_TRUE(client_->SendFrame(DataFrame(8, 0, 3)));
  harness_->PumpUntil(
      [&] {
        std::lock_guard lock(mu);
        return at_hop.size() >= 2;
      },
      400);
  ASSERT_TRUE(hop_client_->RequestRepair(8, DataChannel(0), {1, 2}));
  harness_->PumpUntil(
      [&] {
        std::lock_guard lock(mu);
        return !asked_of_guest.empty() && at_hop.size() >= 3;
      },
      400);
  std::lock_guard lock(mu);
  EXPECT_EQ(asked_of_guest, std::vector<uint32_t>{2}) << "only what the relay did not hold";
  EXPECT_EQ(at_hop, (std::vector<uint32_t>{1, 3, 1})) << "1 again, from the window";
}

// Frame v4 through the hop: a sealed frame with a capture time and extensions reaches the subscriber as it was sent,
// both ways, and opens. The hop routes by the core only: a stream nobody subscribed to, and a stale lossy video
// frame (an older seq, no mark), do not reach it.
// A call's owner (or a viewer) subscribes and unsubscribes: posted to the io lane, never waiting for its turn. The hop
// still learns of it once the lane is free.
TEST_F(MediaRelayServerClientTest, SubscribingNeverWaitsForTheLane) {
  const std::string call_id = "call-subscribe-posted";
  MediaRelayQuoteRequest req;
  req.session_id = call_id;
  req.participants = 2;
  Wait<MediaRelayQuote> quote_wait;
  ASSERT_TRUE(client_->StartQuote("hop", req, quote_wait.Fn(), 8000));
  quote_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(quote_wait.result);
  Wait<MediaRelayAttachResult> attach_wait;
  ASSERT_TRUE(client_->StartAttach(
      "hop", quote_wait.result->quote_id, call_id, call_id, [](MediaDataFrame) {}, attach_wait.Fn(), 8000));
  attach_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(attach_wait.result);

  std::promise<void> holding;
  std::promise<void> let_go;
  std::thread lane([&] {
    harness_->runtime_a->WithIoLock([&] {
      holding.set_value();
      let_go.get_future().wait(); // a drive turn that does not end
    });
  });
  holding.get_future().wait();
  auto calls = std::async(std::launch::async, [&] {
    const bool subscribed = static_cast<bool>(client_->Subscribe(7, VideoChannel(1)));
    const bool unsubscribed = static_cast<bool>(client_->Unsubscribe(7, VideoChannel(1)));
    return subscribed && unsubscribed;
  });
  const bool returned = calls.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
  let_go.set_value();
  lane.join();
  ASSERT_TRUE(returned) << "a subscribe waited for the lane";
  EXPECT_TRUE(calls.get());
  for (int i = 0; i < 20; ++i) {
    harness_->PumpBoth(); // the posted writes go out
  }
  client_->Detach();
}

TEST_F(MediaRelayServerClientTest, AV4FrameWithExtensionsCrossesTheHopAsItWasSent) {
  const std::string call_id = "call-frame-v4";
  MediaRelayQuoteRequest req;
  req.session_id = call_id;
  req.participants = 2;
  Wait<MediaRelayQuote> quote_wait;
  ASSERT_TRUE(client_->StartQuote("hop", req, quote_wait.Fn(), 8000));
  quote_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(quote_wait.result);

  std::mutex got_mu;
  std::vector<MediaDataFrame> at_guest;
  std::vector<MediaDataFrame> at_hop;
  Wait<MediaRelayAttachResult> attach_wait;
  ASSERT_TRUE(client_->StartAttach(
      "hop", quote_wait.result->quote_id, call_id, call_id,
      [&](MediaDataFrame frame) {
        std::lock_guard lock(got_mu);
        at_guest.push_back(std::move(frame));
      },
      attach_wait.Fn(), 8000));
  attach_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(attach_wait.result);
  client_->StartClientFrameReader();
  harness_->PumpUntil([&] { return hop_->RuntimeStats().data_lane_participants == 1; }, 800);
  ASSERT_TRUE(hop_client_->AttachAsLocalHop(call_id, [&](MediaDataFrame frame) {
    std::lock_guard lock(got_mu);
    at_hop.push_back(std::move(frame));
  }));
  ASSERT_TRUE(client_->Subscribe(7, VideoChannel(1)));
  ASSERT_TRUE(hop_client_->Subscribe(8, VideoChannel(1)));
  for (int i = 0; i < 40; ++i) {
    harness_->PumpBoth();
  }

  const crypto::ByteVector key(32, 0x5a);
  const std::string context = "call-media-sfu|" + call_id;
  const auto sealed = [&](uint32_t stream, uint32_t seq, uint8_t mark) {
    MediaDataFrame f;
    f.stream_id = stream;
    f.channel_id = VideoChannel(1);
    f.channel_type = MediaChannelType::LatestLossy;
    f.seq = seq;
    f.mark = mark;
    f.capture_ts = 0xFFFFFFF0u + seq; // near the wrap
    f.instance = 0x0102030405060708ull;
    f.extensions = {MediaFrameExtension{0x05, {0xAA, 0xBB}}, MediaFrameExtension{0x7F, {}}};
    EXPECT_TRUE(SealMediaFrame(key, context, 1, f, std::vector<uint8_t>{'v', 'i', 'd'}));
    return f;
  };
  const auto from_guest = sealed(8, 5, 1);
  ASSERT_TRUE(client_->SendFrame(from_guest));
  ASSERT_TRUE(client_->SendFrame(sealed(8, 4, 0))) << "stale: older than the keyframe the hop's participant has";
  ASSERT_TRUE(client_->SendFrame(sealed(9, 6, 1))) << "a stream nobody subscribed to";
  const auto to_guest = sealed(7, 2, 1);
  ASSERT_TRUE(hop_client_->SendFrame(to_guest));
  harness_->PumpUntil(
      [&] {
        std::lock_guard lock(got_mu);
        return !at_hop.empty() && !at_guest.empty();
      },
      800);
  for (int i = 0; i < 40; ++i) {
    harness_->PumpBoth();
  }

  {
    // Let go before detaching: the frame callbacks take got_mu on the lane, under the io lock, and Detach takes it.
    std::lock_guard lock(got_mu);
    ASSERT_EQ(at_hop.size(), 1u) << "only the subscribed stream's fresh frame";
    EXPECT_EQ(EncodeMediaDataFrame(at_hop[0]), EncodeMediaDataFrame(from_guest)) << "header and payload as sent";
    EXPECT_EQ(at_hop[0].capture_ts, from_guest.capture_ts);
    EXPECT_EQ(at_hop[0].extensions, from_guest.extensions);
    auto opened = OpenMediaFrame(key, context, 1, at_hop[0]);
    ASSERT_TRUE(opened) << opened.error().message;
    EXPECT_EQ(*opened, (std::vector<uint8_t>{'v', 'i', 'd'}));
    ASSERT_EQ(at_guest.size(), 1u);
    EXPECT_EQ(EncodeMediaDataFrame(at_guest[0]), EncodeMediaDataFrame(to_guest));
    EXPECT_TRUE(OpenMediaFrame(key, context, 1, at_guest[0]));
  }
  client_->Detach();
  hop_client_->Detach();
}

// The attach is done once its data lane is open; a lane the hop lost (reset: busy, restarted) is opened again. Media
// sent meanwhile is dropped, never put on the reliable control channel: there it was resent for seconds on a busy
// hop and arrived later and later (stress lab 2026-11-10/11: up to 18 s late). Media rides the lane only.
TEST_F(MediaRelayServerClientTest, NoMediaGoesOnTheControlChannelWhileTheLaneIsNotOpen) {
  const std::string call_id = "call-lane-again";
  MediaRelayQuoteRequest req;
  req.session_id = call_id;
  req.participants = 2;
  Wait<MediaRelayQuote> quote_wait;
  ASSERT_TRUE(client_->StartQuote("hop", req, quote_wait.Fn(), 8000));
  quote_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(quote_wait.result);
  hop_->SetResetDataLanesForTest(1);
  Wait<MediaRelayAttachResult> attach_wait;
  ASSERT_TRUE(client_->StartAttach(
      "hop", quote_wait.result->quote_id, call_id, call_id, [](MediaDataFrame) {}, attach_wait.Fn(), 8000));
  harness_->PumpUntil([&] { return hop_->RuntimeStats().active_participants == 1; }, 800);
  // The hop's own participant hears stream 3: whatever reaches the hop from the guest, by any channel, reaches it.
  std::atomic<int> local_frames{0};
  ASSERT_TRUE(hop_client_->AttachAsLocalHop(call_id, [&](MediaDataFrame) { local_frames.fetch_add(1); }));
  ASSERT_TRUE(hop_client_->Subscribe(3, 0));
  for (int i = 0; i < 40; ++i) {
    harness_->PumpBoth();
  }
  ASSERT_FALSE(attach_wait.done.load()) << "the hop reset the first lane: no media path yet, no attach";
  ASSERT_FALSE(client_->HealthSnapshot().data_lane);
  ASSERT_FALSE(client_->IsAttached());
  MediaDataFrame gap;
  gap.stream_id = 3;
  gap.payload = {1};
  EXPECT_TRUE(client_->SendFrame(gap)) << "a dropped frame is lost media, not a failure";
  EXPECT_EQ(client_->HealthSnapshot().lane_wait_drops, 1u);
  for (int i = 0; i < 40; ++i) {
    harness_->PumpBoth();
  }
  EXPECT_EQ(local_frames.load(), 0) << "the frame went to the hop without a lane";

  // The retry runs on real time (1 s after the first failure): pump until it binds, a few seconds at most.
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(6);
  while (std::chrono::steady_clock::now() < until && !attach_wait.done.load()) {
    harness_->PumpBoth();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_TRUE(attach_wait.done.load());
  ASSERT_TRUE(attach_wait.result) << attach_wait.result.error().message;
  EXPECT_TRUE(client_->HealthSnapshot().data_lane) << "the client never opened its lane again";
  harness_->PumpUntil([&] { return hop_->RuntimeStats().data_lane_participants == 1; }, 800);
  EXPECT_EQ(hop_->RuntimeStats().data_lane_participants, 1u) << "the hop never bound the new lane";
  EXPECT_TRUE(client_->SendFrame(gap));
  harness_->PumpUntil([&] { return local_frames.load() >= 1; }, 800);
  EXPECT_EQ(local_frames.load(), 1) << "on the lane once it opened";
  EXPECT_EQ(client_->HealthSnapshot().lane_wait_drops, 1u);
  hop_client_->Detach();
}

// A hop that does not serve the data lane is no media hop: the attach fails (the caller picks another hop or path),
// and the hop lets the participant go. There is no media on the control channel to fall back to.
TEST_F(MediaRelayServerClientTest, AHopThatServesNoLaneFailsTheAttach) {
  const std::string call_id = "call-no-lane";
  MediaRelayQuoteRequest req;
  req.session_id = call_id;
  req.participants = 2;
  Wait<MediaRelayQuote> quote_wait;
  ASSERT_TRUE(client_->StartQuote("hop", req, quote_wait.Fn(), 8000));
  quote_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(quote_wait.result);
  harness_->runtime_b->RemoveProtocolHandler(kMediaRelayDataProtocolId);
  harness_->runtime_b->SetRefuseUnhandledOpens(true);
  Wait<MediaRelayAttachResult> attach_wait;
  ASSERT_TRUE(client_->StartAttach(
      "hop", quote_wait.result->quote_id, call_id, call_id, [](MediaDataFrame) {}, attach_wait.Fn(), 8000));
  attach_wait.PumpUntilDone(*harness_);
  ASSERT_FALSE(attach_wait.result);
  EXPECT_EQ(attach_wait.result.error().GetCode(), MediaRelayErr::HopRefused) << attach_wait.result.error().message;
  EXPECT_FALSE(client_->IsAttached());
  EXPECT_FALSE(client_->HealthSnapshot().attached);
  harness_->PumpUntil([&] { return hop_->RuntimeStats().active_participants == 0; }, 800);
  EXPECT_EQ(hop_->RuntimeStats().active_participants, 0u) << "the hop still holds the participant";
}

// The leave path detaches on its own thread while the mesh pump runs: the data lane closes under the io lock like
// the control channel. Closed under `mu` alone, its Close went through the mux the pump was using at that moment, and
// a leaving member hung (lab group_call_placed_by_stranger, 2026-11-03). ThreadSanitizer flags it here.
TEST_F(MediaRelayServerClientTest, ADetachOnAnotherThreadClosesTheDataLaneUnderTheIoLock) {
  const std::string call_id = "call-detach-race";
  MediaRelayQuoteRequest req;
  req.session_id = call_id;
  req.participants = 2;
  Wait<MediaRelayQuote> quote_wait;
  ASSERT_TRUE(client_->StartQuote("hop", req, quote_wait.Fn(), 8000));
  quote_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(quote_wait.result);
  Wait<MediaRelayAttachResult> attach_wait;
  ASSERT_TRUE(client_->StartAttach(
      "hop", quote_wait.result->quote_id, call_id, call_id, [](MediaDataFrame) {}, attach_wait.Fn(), 8000));
  attach_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(attach_wait.result);
  client_->StartClientFrameReader();
  harness_->PumpUntil([&] { return hop_->RuntimeStats().data_lane_participants == 1; }, 800);
  ASSERT_EQ(hop_->RuntimeStats().data_lane_participants, 1u);
  ASSERT_TRUE(hop_client_->AttachAsLocalHop(call_id, [](MediaDataFrame) {}));
  ASSERT_TRUE(client_->Subscribe(7, 0));
  for (int i = 0; i < 20; ++i) {
    harness_->PumpBoth();
  }

  // The hop keeps sending on the lane, so the client's pump works its mux while the leave closes it.
  std::atomic<bool> detached{false};
  std::thread leaver([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    client_->Detach();
    detached.store(true);
  });
  MediaDataFrame to_guest;
  to_guest.stream_id = 7;
  to_guest.payload = {1, 2, 3};
  for (int i = 0; i < 2000 && !detached.load(); ++i) {
    (void)hop_client_->SendFrame(to_guest);
    harness_->PumpBoth();
  }
  leaver.join();
  ASSERT_TRUE(detached.load()) << "Detach never returned";
  EXPECT_FALSE(client_->HealthSnapshot().data_lane);
  harness_->PumpUntil([&] { return hop_->RuntimeStats().data_lane_participants == 0; }, 800);
  EXPECT_EQ(hop_->RuntimeStats().data_lane_participants, 0u) << "the hop saw the lane close";
}

// The relay answers the publisher's offer with the levels it carries, and drops that publisher's video of any other
// level — and any reserved channel — at ingest.
TEST_F(MediaRelayServerClientTest, RelayCarriesOnlyTheVideoLevelsItAnswered) {
  hop_->SetVideoPolicy(MediaRelayVideoPolicy{{2}, /*carry_levels=*/1, /*strict=*/false});
  const std::string session = "show-levels";
  MediaRelayQuoteRequest req;
  req.session_id = session;
  req.video_levels = {1, 2};
  req.video_parallel = 2;

  Wait<MediaRelayQuote> quote_wait;
  ASSERT_TRUE(client_->StartQuote("hop", req, quote_wait.Fn(), 8000));
  quote_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(quote_wait.result && quote_wait.result->ok);
  EXPECT_EQ(quote_wait.result->video_levels, std::vector<uint8_t>{2}) << "the relay's level, one of them";

  Wait<MediaRelayAttachResult> attach_wait;
  ASSERT_TRUE(client_->StartAttach("hop", quote_wait.result->quote_id, session, session, {}, attach_wait.Fn(), 8000));
  attach_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(attach_wait.result && attach_wait.result->ok);

  constexpr uint16_t kReservedChannel = 0x21;
  std::atomic<int> low{0};
  std::atomic<int> high{0};
  std::atomic<int> reserved{0};
  ASSERT_TRUE(hop_client_->AttachAsLocalHop(session, [&](MediaDataFrame frame) {
    if (frame.channel_id == kReservedChannel) {
      reserved.fetch_add(1);
      return;
    }
    (frame.channel_id == VideoChannel(1) ? low : high).fetch_add(1);
  }));
  ASSERT_TRUE(hop_client_->Subscribe(7, VideoChannel(1)));
  ASSERT_TRUE(hop_client_->Subscribe(7, VideoChannel(2)));
  ASSERT_TRUE(hop_client_->Subscribe(7, kReservedChannel));
  for (int i = 0; i < 40; ++i) {
    harness_->PumpBoth();
  }

  MediaDataFrame frame;
  frame.stream_id = 7;
  frame.channel_type = MediaChannelType::LatestLossy;
  frame.mark = 1;
  frame.payload = {1, 2, 3};
  frame.channel_id = VideoChannel(1);
  ASSERT_TRUE(client_->SendFrame(frame));
  frame.channel_id = kReservedChannel;
  frame.seq = 1;
  ASSERT_TRUE(client_->SendFrame(frame));
  frame.channel_id = VideoChannel(2);
  frame.seq = 2;
  ASSERT_TRUE(client_->SendFrame(frame));
  harness_->PumpUntil([&] { return high.load() >= 1; }, 800);
  for (int i = 0; i < 40; ++i) {
    harness_->PumpBoth();
  }
  EXPECT_EQ(high.load(), 1);
  EXPECT_EQ(low.load(), 0) << "a level the relay did not agree to carry was fanned out";
  EXPECT_EQ(reserved.load(), 0) << "a reserved channel was fanned out";
  client_->Detach();
  hop_client_->Detach();
}

TEST_F(MediaRelayServerClientTest, StrictRelayRefusesAPublisherWithoutItsLevel) {
  hop_->SetVideoPolicy(MediaRelayVideoPolicy{{2}, 1, /*strict=*/true});
  MediaRelayQuoteRequest req;
  req.session_id = "show-strict";
  req.video_levels = {1};
  Wait<MediaRelayQuote> wait;
  ASSERT_TRUE(client_->StartQuote("hop", req, wait.Fn(), 5000));
  wait.PumpUntilDone(*harness_);
  ASSERT_FALSE(wait.result);
  EXPECT_EQ(wait.result.error().GetCode(), MediaRelayErr::HopRefused);
  EXPECT_NE(wait.result.error().message.find("video level"), std::string::npos);
}

} // namespace
} // namespace pp::mesh

namespace pp::mesh {
namespace {

class AmpMediaRelayClientLossTest : public MediaRelayServerClientTest {
protected:
  void Attach(const std::string& session) {
    MediaRelayQuoteRequest req;
    req.session_id = session;
    Wait<MediaRelayQuote> quote_wait;
    ASSERT_TRUE(client_->StartQuote("hop", req, quote_wait.Fn(), 8000));
    quote_wait.PumpUntilDone(*harness_);
    ASSERT_TRUE(quote_wait.result && quote_wait.result->ok);
    Wait<MediaRelayAttachResult> attach_wait;
    ASSERT_TRUE(client_->StartAttach("hop", quote_wait.result->quote_id, session, session, {}, attach_wait.Fn(), 8000));
    attach_wait.PumpUntilDone(*harness_);
    ASSERT_TRUE(attach_wait.result && attach_wait.result->ok);
  }
};

// Features register once (calls at mesh wiring) — every later attach must keep the observer, or
// guest reattach-on-loss never runs after the first attach.
TEST_F(AmpMediaRelayClientLossTest, ObserverStaysRegisteredAcrossAttaches) {
  std::atomic<int> lost{0};
  const uint64_t token = client_->AddClientTransportLostObserver([&lost](MediaRelayClientLoss loss) {
    if (loss == MediaRelayClientLoss::TransportLost) {
      lost.fetch_add(1);
    }
  });
  Attach("session-1");
  Attach("session-2");
  hop_->Stop(); // hop goes away: the client channel dies
  harness_->PumpUntil([&lost] { return lost.load() > 0; }, 800);
  EXPECT_EQ(lost.load(), 1);
  client_->RemoveClientTransportLostObserver(token);
}

// Observers hear losses, replacement by another attach and a Detach, each named — so a feature
// that only reattaches on a dead transport never mistakes a replacement for a loss.
TEST_F(AmpMediaRelayClientLossTest, ObserversHearReplacementDetachAndLoss) {
  std::mutex mu;
  std::vector<MediaRelayClientLoss> seen;
  const uint64_t token = client_->AddClientTransportLostObserver([&](MediaRelayClientLoss loss) {
    std::lock_guard lock(mu);
    seen.push_back(loss);
  });
  ASSERT_NE(token, 0u);
  const auto count = [&]() {
    std::lock_guard lock(mu);
    return seen.size();
  };
  Attach("viewer");
  EXPECT_EQ(count(), 0u) << "first attach replaces nothing";
  Attach("call");
  harness_->PumpUntil([&] { return count() >= 1; }, 400);
  client_->Detach();
  harness_->PumpUntil([&] { return count() >= 2; }, 400);
  Attach("again");
  hop_->Stop();
  harness_->PumpUntil([&] { return count() >= 3; }, 800);
  std::lock_guard lock(mu);
  ASSERT_EQ(seen.size(), 3u);
  EXPECT_EQ(seen[0], MediaRelayClientLoss::Replaced);
  EXPECT_EQ(seen[1], MediaRelayClientLoss::Detached);
  EXPECT_EQ(seen[2], MediaRelayClientLoss::TransportLost);
  client_->RemoveClientTransportLostObserver(token);
}

// A participant whose channel ends is released: a client leaving (Detach closes the channel; no
// detach op is sent) used to stay in the hop's session for the node's lifetime — participants
// piled up with every call, and the pump kept fanning out to them.
TEST_F(AmpMediaRelayClientLossTest, HopReleasesAParticipantWhoseChannelEnds) {
  for (int round = 0; round < 3; ++round) {
    Attach("leaving");
    EXPECT_EQ(hop_->RuntimeStats().active_participants, 1u);
    client_->Detach();
    harness_->PumpUntil([this] { return hop_->RuntimeStats().active_participants == 0; }, 800);
    EXPECT_EQ(hop_->RuntimeStats().active_participants, 0u) << "round " << round;
  }
}

// Call-scoped admission (CALLS.md): a non-contact may join a call while its session exists. A
// session outlives its last participant by a grace — everyone dropping at once (links flap) and
// re-attaching in any order still works — and is dropped after it: the call is over, and a new
// session for the call id needs contact admission again (it used to be hosted forever).
TEST_F(AmpMediaRelayClientLossTest, EmptiedSessionAdmitsNonContactsOnlyWithinItsGrace) {
  hop_->SetEmptySessionGraceForTest(std::chrono::milliseconds(300));
  MediaRelayAdmissionPolicy contacts_only;
  contacts_only.serve_scope_mask = kRelayScopeLinkSiteSocial;
  contacts_only.contact_peer_ids = {harness_->peer_id_a};
  hop_->SetAdmissionPolicy(contacts_only);
  Attach("scoped-call"); // a contact opens the session

  contacts_only.contact_peer_ids = {"someone-else"}; // the client is now a non-contact
  hop_->SetAdmissionPolicy(contacts_only);
  auto quote = [this]() {
    MediaRelayQuoteRequest req;
    req.session_id = "scoped-call";
    Wait<MediaRelayQuote> wait;
    EXPECT_TRUE(client_->StartQuote("hop", req, wait.Fn(), 5000));
    wait.PumpUntilDone(*harness_);
    return std::move(wait.result);
  };
  EXPECT_TRUE(quote()) << "session live: call-scoped admission";

  client_->Detach();
  harness_->PumpUntil([this] { return hop_->RuntimeStats().active_participants == 0; }, 800);
  EXPECT_TRUE(quote()) << "emptied, within the grace: still the call's session";

  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  // The hop's next tick drops the expired session: io ticks run on Amp's housekeeping cadence (its clock).
  harness_->clock->Advance(pp::amp::kDefaultHousekeepingInterval.count());
  harness_->PumpBoth();
  auto refused = quote();
  ASSERT_FALSE(refused) << "after the grace the call is over";
  EXPECT_EQ(refused.error().GetCode(), MediaRelayErr::HopRefused) << refused.error().message;
}

// One-way media (a broadcaster only sends, a viewer only receives) leaves one end without RX:
// the client marks its hop link hot so keepalive echoes keep it alive past the 5 s cold window.
TEST_F(AmpMediaRelayClientLossTest, PublishOnlyClientSurvivesLongSilenceFromTheHop) {
  std::atomic<int> lost{0};
  const uint64_t token = client_->AddClientTransportLostObserver([&lost](MediaRelayClientLoss loss) {
    if (loss == MediaRelayClientLoss::TransportLost) {
      lost.fetch_add(1);
    }
  });
  Attach("publish-only");
  for (int i = 0; i < 12000; ++i) { // 12 s of virtual time, nothing received from the hop
    harness_->PumpBoth();
  }
  EXPECT_EQ(lost.load(), 0);
  EXPECT_TRUE(client_->IsAttached());
  client_->RemoveClientTransportLostObserver(token);
}

// A write the mux refuses (here: an oversized frame) fails the data lane inside SendFrame, and its closed callback
// runs. SendFrame used to enqueue under the coordinator lock, which a closed callback takes too: the sending thread
// (the engine's capture thread) deadlocked, then the pump. A lane that fails is opened again; the attach stays.
TEST_F(AmpMediaRelayClientLossTest, AWriteThatFailsTheLaneDoesNotDeadlockTheSender) {
  Attach("sender");
  ASSERT_TRUE(client_->HealthSnapshot().data_lane);
  MediaDataFrame oversized;
  oversized.stream_id = 7;
  oversized.payload.assign(32u * 1024u * 1024u, 0xAB);
  auto sent = std::async(std::launch::async, [&]() { return client_->SendFrame(oversized); });
  ASSERT_EQ(sent.wait_for(std::chrono::seconds(5)), std::future_status::ready) << "sender deadlocked";
  (void)sent.get();
  for (int i = 0; i < 40; ++i) {
    harness_->PumpBoth();
  }
  EXPECT_TRUE(client_->IsAttached()) << "a lane that fails is not the session";
}

// Service load (docs/PEER_REACH.md § Service load): a hop's quote says its
// group-call level, and the client keeps it.
TEST_F(MediaRelayServerClientTest, AQuoteSaysTheHopsLevel) {
  ServiceLoadMonitor load;
  PeerLoadBook book;
  hop_->SetLoadMonitor(&load);
  client_->SetPeerLoadBook(&book);
  MediaRelayQuoteRequest req;
  req.session_id = "call-level";
  Wait<MediaRelayQuote> wait;
  ASSERT_TRUE(client_->StartQuote("hop", req, wait.Fn(), 8000));
  wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(wait.result) << wait.result.error().message;
  EXPECT_EQ(book.Load("hop", MeshService::MediaRelay, PeerLoadBook::NowMs()), ServiceLoad::Open);
}

// A full hop opens no new call: busy, and the refusal says full.
TEST_F(MediaRelayServerClientTest, AFullHopRefusesANewCallAndSaysSo) {
  ServiceLoadMonitor load;
  PeerLoadBook book;
  hop_->SetLoadMonitor(&load);
  client_->SetPeerLoadBook(&book);
  load.SetPressure(MeshService::MediaRelay, "cpu", 1.0);
  MediaRelayQuoteRequest req;
  req.session_id = "call-new";
  Wait<MediaRelayQuote> wait;
  ASSERT_TRUE(client_->StartQuote("hop", req, wait.Fn(), 8000));
  wait.PumpUntilDone(*harness_);
  ASSERT_FALSE(wait.result);
  EXPECT_EQ(wait.result.error().GetCode(), MediaRelayErr::HopBusy) << wait.result.error().message;
  EXPECT_EQ(book.Load("hop", MeshService::MediaRelay, PeerLoadBook::NowMs()), ServiceLoad::Full);
}

// A call the hop already hosts still takes its members when the hop is full:
// refusing them would split the call.
TEST_F(MediaRelayServerClientTest, AFullHopStillTakesAMemberOfACallItHosts) {
  ServiceLoadMonitor load;
  hop_->SetLoadMonitor(&load);
  MediaRelayQuoteRequest req;
  req.session_id = "call-hosted";
  Wait<MediaRelayQuote> quote_wait;
  ASSERT_TRUE(client_->StartQuote("hop", req, quote_wait.Fn(), 8000));
  quote_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(quote_wait.result) << quote_wait.result.error().message;
  Wait<MediaRelayAttachResult> attach_wait;
  ASSERT_TRUE(client_->StartAttach("hop", quote_wait.result->quote_id, req.session_id, req.session_id, {},
                                   attach_wait.Fn(), 8000));
  attach_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(attach_wait.result) << attach_wait.result.error().message;

  load.SetDraining(true);
  Wait<MediaRelayQuote> again;
  ASSERT_TRUE(client_->StartQuote("hop", req, again.Fn(), 8000));
  again.PumpUntilDone(*harness_);
  EXPECT_TRUE(again.result) << (again.result ? "" : again.result.error().message);
  MediaRelayQuoteRequest other;
  other.session_id = "call-other";
  Wait<MediaRelayQuote> refused;
  ASSERT_TRUE(client_->StartQuote("hop", other, refused.Fn(), 8000));
  refused.PumpUntilDone(*harness_);
  EXPECT_FALSE(refused.result) << "a new call is refused";
}

// The operator's capacity is the group calls' 1.0: a hop sized for one call is full while it hosts it,
// and a second call hears so.
TEST_F(MediaRelayServerClientTest, AHopHostsAsManyCallsAsItsCapacity) {
  ServiceLoadMonitor load;
  PeerLoadBook book;
  hop_->SetLoadMonitor(&load);
  hop_->SetMaxSessions(1);
  client_->SetPeerLoadBook(&book);
  MediaRelayQuoteRequest req;
  req.session_id = "call-one";
  Wait<MediaRelayQuote> quote_wait;
  ASSERT_TRUE(client_->StartQuote("hop", req, quote_wait.Fn(), 8000));
  quote_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(quote_wait.result) << quote_wait.result.error().message;
  Wait<MediaRelayAttachResult> attach_wait;
  ASSERT_TRUE(client_->StartAttach("hop", quote_wait.result->quote_id, req.session_id, req.session_id, {},
                                   attach_wait.Fn(), 8000));
  attach_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(attach_wait.result) << attach_wait.result.error().message;

  MediaRelayQuoteRequest other;
  other.session_id = "call-two";
  Wait<MediaRelayQuote> refused;
  ASSERT_TRUE(client_->StartQuote("hop", other, refused.Fn(), 8000));
  refused.PumpUntilDone(*harness_);
  ASSERT_FALSE(refused.result) << "a second call is refused";
  EXPECT_EQ(refused.result.error().GetCode(), MediaRelayErr::HopBusy) << refused.result.error().message;
  EXPECT_EQ(book.Load("hop", MeshService::MediaRelay, PeerLoadBook::NowMs()), ServiceLoad::Full);
  EXPECT_DOUBLE_EQ(load.Pressure(MeshService::MediaRelay), 1.0) << "a request reads the hop's pressure as it arrives";
}

// The hop's group-call level follows its calls between requests too: other services' replies say it ("loads"),
// so a level only a request moved would stay full after the calls ended, with no one asking again.
TEST_F(MediaRelayServerClientTest, AHopsLevelFollowsItsCallsWithoutARequest) {
  ServiceLoadMonitor load;
  hop_->SetLoadMonitor(&load);
  hop_->SetMaxSessions(1);
  hop_->SetEmptySessionGraceForTest(std::chrono::milliseconds{0});
  MediaRelayQuoteRequest req;
  req.session_id = "call-ends";
  Wait<MediaRelayQuote> quote_wait;
  ASSERT_TRUE(client_->StartQuote("hop", req, quote_wait.Fn(), 8000));
  quote_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(quote_wait.result) << quote_wait.result.error().message;
  Wait<MediaRelayAttachResult> attach_wait;
  ASSERT_TRUE(client_->StartAttach("hop", quote_wait.result->quote_id, req.session_id, req.session_id, {},
                                   attach_wait.Fn(), 8000));
  attach_wait.PumpUntilDone(*harness_);
  ASSERT_TRUE(attach_wait.result) << attach_wait.result.error().message;
  harness_->PumpUntil([&] { return load.Level(MeshService::MediaRelay) == ServiceLoad::Full; }, 800);
  EXPECT_EQ(load.Level(MeshService::MediaRelay), ServiceLoad::Full) << "hosting its one call, the hop is full";

  client_->Detach();
  harness_->PumpUntil([&] { return load.Level(MeshService::MediaRelay) == ServiceLoad::Open; }, 800);
  EXPECT_EQ(load.Level(MeshService::MediaRelay), ServiceLoad::Open) << "the call ended: open again, unasked";
}

// Publishers (contracts/media MEDIA_FRAMES § The media relay's control, `publishers`): a seat that publishes only data —
// an in-band product's first signal is a data frame — is announced on that first frame; the frame itself went to no one
// (nobody had subscribed), and a subscriber takes it back from the relay's window with a repair. Its leaving is told
// too. A seat is never told its own streams.
TEST_F(MediaRelayServerClientTest, ADataOnlyPublisherIsAnnouncedOnItsFirstFrameAndLeavesWithItsSeat) {
  PublisherLog guest_log;
  PublisherLog hop_log;
  client_->SetPublisherHandler(guest_log.Fn());
  hop_client_->SetPublisherHandler(hop_log.Fn());
  std::mutex mu;
  std::vector<uint32_t> at_guest;
  const auto quote = AttachGuestAndHop(
      "call-publishers", /*data=*/true,
      [&](MediaDataFrame frame) {
        std::lock_guard lock(mu);
        at_guest.push_back(frame.seq);
      },
      [](MediaDataFrame) {}, /*publishers=*/true);
  ASSERT_TRUE(quote.has_value());
  EXPECT_TRUE(quote->publishers) << "the relay says it announces, as asked";
  PumpRounds(20);
  EXPECT_TRUE(guest_log.Events().empty()) << "no one publishes yet: the full set is empty";

  ASSERT_TRUE(hop_client_->SendFrame(DataFrame(7, 1, 1))); // the newcomer's signal: data, never audio
  harness_->PumpUntil([&] { return !guest_log.Events().empty(); }, 400);
  EXPECT_EQ(guest_log.Events(), std::vector<int64_t>{7});
  ASSERT_TRUE(hop_client_->SendFrame(DataFrame(7, 1, 2)));
  PumpRounds(20);
  EXPECT_EQ(guest_log.Events(), std::vector<int64_t>{7}) << "announced once";
  {
    std::lock_guard lock(mu);
    EXPECT_TRUE(at_guest.empty()) << "not subscribed: announcing does not forward";
  }
  ASSERT_TRUE(client_->Subscribe(7, DataChannel(1)));
  PumpRounds(20);
  ASSERT_TRUE(client_->RequestRepair(7, DataChannel(1), {1, 2}));
  harness_->PumpUntil(
      [&] {
        std::lock_guard lock(mu);
        return at_guest.size() >= 2;
      },
      400);
  {
    std::lock_guard lock(mu);
    EXPECT_EQ(at_guest, (std::vector<uint32_t>{1, 2})) << "the first frames, back from the window";
  }

  ASSERT_TRUE(client_->SendFrame(DataFrame(9, 1, 1)));
  harness_->PumpUntil([&] { return !hop_log.Events().empty(); }, 400);
  EXPECT_EQ(hop_log.Events(), std::vector<int64_t>{9}) << "the hop's own seat hears the guest, not itself";
  EXPECT_EQ(guest_log.Events(), std::vector<int64_t>{7}) << "the guest is not told its own stream";

  client_->Detach(); // a remote seat leaving: its stream leaves for the others
  harness_->PumpUntil([&] { return hop_log.Events().size() >= 2; }, 400);
  EXPECT_EQ(hop_log.Events(), (std::vector<int64_t>{9, -9}));
  ASSERT_TRUE(AttachGuest("call-publishers", /*publishers=*/true).has_value());
  harness_->PumpUntil([&] { return guest_log.Events().size() >= 2; }, 400);
  EXPECT_EQ(guest_log.Events(), (std::vector<int64_t>{7, 7})) << "back: the full set again, the old one forgotten";

  hop_client_->Detach();
  harness_->PumpUntil([&] { return guest_log.Events().size() >= 3; }, 400);
  EXPECT_EQ(guest_log.Events(), (std::vector<int64_t>{7, 7, -7})) << "its streams leave with its seat";
}

// A seat that attaches after others published hears the full set right after its attach reply.
TEST_F(MediaRelayServerClientTest, ALateSeatHearsWhoAlreadyPublishes) {
  ASSERT_TRUE(hop_client_->AttachAsLocalHop("call-late", [](MediaDataFrame) {}));
  ASSERT_TRUE(hop_client_->SendFrame(DataFrame(3, 1, 1)));
  ASSERT_TRUE(hop_client_->SendFrame(DataFrame(4, 2, 1)));
  PumpRounds(10);
  PublisherLog guest_log;
  client_->SetPublisherHandler(guest_log.Fn());
  const auto quote = AttachGuest("call-late", /*publishers=*/true);
  ASSERT_TRUE(quote.has_value());
  harness_->PumpUntil([&] { return guest_log.Events().size() >= 2; }, 400);
  auto events = guest_log.Events();
  std::sort(events.begin(), events.end());
  EXPECT_EQ(events, (std::vector<int64_t>{3, 4}));
}

// Additive: a seat that did not offer `publishers` is told nothing (a released one reads no such op), and its quote
// says the relay will not tell it.
TEST_F(MediaRelayServerClientTest, ASeatThatDidNotOfferIsToldNothing) {
  PublisherLog guest_log;
  client_->SetPublisherHandler(guest_log.Fn());
  const auto quote = AttachGuestAndHop(
      "call-no-publishers", /*data=*/true, [](MediaDataFrame) {}, [](MediaDataFrame) {},
      /*publishers=*/false);
  ASSERT_TRUE(quote.has_value());
  EXPECT_FALSE(quote->publishers);
  ASSERT_TRUE(hop_client_->SendFrame(DataFrame(7, 1, 1)));
  PumpRounds(40);
  EXPECT_TRUE(guest_log.Events().empty());
}

// The relay announces at most kMediaRelayMaxAnnouncedStreamsPerParticipant streams of one seat; a further one is not
// announced, and its frames are forwarded as any other's.
TEST_F(MediaRelayServerClientTest, StreamsPastTheCapAreNotAnnouncedButStillForwarded) {
  PublisherLog guest_log;
  client_->SetPublisherHandler(guest_log.Fn());
  std::mutex mu;
  std::vector<uint32_t> streams_at_guest;
  const auto quote = AttachGuestAndHop(
      "call-cap", /*data=*/true,
      [&](MediaDataFrame frame) {
        std::lock_guard lock(mu);
        streams_at_guest.push_back(frame.stream_id);
      },
      [](MediaDataFrame) {}, /*publishers=*/true);
  ASSERT_TRUE(quote.has_value());
  const uint32_t past_cap = 100 + static_cast<uint32_t>(kMediaRelayMaxAnnouncedStreamsPerParticipant);
  ASSERT_TRUE(client_->Subscribe(past_cap, DataChannel(1)));
  PumpRounds(10);
  for (uint32_t stream = 100; stream <= past_cap; ++stream) {
    ASSERT_TRUE(hop_client_->SendFrame(DataFrame(stream, 1, 1)));
    PumpRounds(2);
  }
  harness_->PumpUntil([&] { return guest_log.Events().size() >= kMediaRelayMaxAnnouncedStreamsPerParticipant; }, 800);
  PumpRounds(20);
  const auto events = guest_log.Events();
  EXPECT_EQ(events.size(), kMediaRelayMaxAnnouncedStreamsPerParticipant);
  EXPECT_EQ(std::count(events.begin(), events.end(), int64_t{past_cap}), 0) << "past the cap: not announced";
  std::lock_guard lock(mu);
  EXPECT_EQ(streams_at_guest, std::vector<uint32_t>{past_cap}) << "but forwarded to its subscriber";
}

// The relay's quotes state the host's terms (MB005): the pushed ones, or a hook's per quote (the hook sees the asker).
TEST_F(MediaRelayServerClientTest, QuotesStateTheHostsTerms) {
  const auto quote_once = [&](const std::string& call_id) -> std::optional<MediaRelayQuote> {
    MediaRelayQuoteRequest req;
    req.session_id = call_id;
    req.participants = 2;
    Wait<MediaRelayQuote> wait;
    if (!client_->StartQuote("hop", req, wait.Fn(), 8000)) {
      return std::nullopt;
    }
    wait.PumpUntilDone(*harness_);
    if (!wait.result) {
      return std::nullopt;
    }
    return *wait.result;
  };
  auto plain = quote_once("call-terms-default");
  ASSERT_TRUE(plain.has_value());
  EXPECT_EQ(plain->pricing_mode, "volunteer");
  EXPECT_EQ(plain->rate, 0.0);

  MediaRelayTerms paid;
  paid.rate = 1.5;
  hop_->SetTerms(paid);
  auto priced = quote_once("call-terms-paid");
  ASSERT_TRUE(priced.has_value());
  EXPECT_EQ(priced->pricing_mode, "paid");
  EXPECT_EQ(priced->rate, 1.5);

  std::string asked_by;
  hop_->SetQuoteHook([&asked_by](const MediaRelayQuoteContext& context) -> std::optional<MediaRelayTerms> {
    asked_by = context.peer_id;
    return MediaRelayTerms{}; // this asker: free
  });
  auto hooked = quote_once("call-terms-hook");
  ASSERT_TRUE(hooked.has_value());
  EXPECT_EQ(hooked->pricing_mode, "volunteer");
  EXPECT_EQ(asked_by, harness_->peer_id_a) << "the asker's PeerId";
}

// The strangers rule (MB005): evaluated against the node's reachability at each admission.
TEST_F(MediaRelayServerClientTest, AStrangerIsServedAsTheRuleSays) {
  auto unreachable = std::make_shared<std::atomic<bool>>(true);
  hop_->SetUnreachable([unreachable]() { return unreachable->load(); });
  MediaRelayAdmissionPolicy policy;
  policy.contact_peer_ids = {"someone-else"};
  policy.strangers = RelayStrangers::UnlessUnreachable;
  hop_->SetAdmissionPolicy(policy);
  const auto quoted = [&](const std::string& call_id) {
    MediaRelayQuoteRequest req;
    req.session_id = call_id;
    req.participants = 2;
    Wait<MediaRelayQuote> wait;
    if (!client_->StartQuote("hop", req, wait.Fn(), 8000)) {
      return false;
    }
    wait.PumpUntilDone(*harness_);
    return static_cast<bool>(wait.result);
  };
  EXPECT_FALSE(quoted("call-strangers-1")) << "unreachable: refused";
  unreachable->store(false);
  EXPECT_TRUE(quoted("call-strangers-2")) << "reachable again: served, nothing pushed";
  policy.strangers = RelayStrangers::Never;
  hop_->SetAdmissionPolicy(policy);
  EXPECT_FALSE(quoted("call-strangers-3"));
}

} // namespace
} // namespace pp::mesh
