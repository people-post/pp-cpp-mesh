// A quote's id and a session's token are ids a peer must not guess (NewMediaRelayId): a quote id was a count
// ("q1", "q2", …) a stranger could name to accept a quote another peer was given.

#include "mesh/l4/media_relay/MediaRelayBundleLogic.h"
#include "mesh/l4/media_relay/MediaRelayErr.h"
#include "mesh/l4/media_relay/serve/MediaRelayServer.h"

#include "common/ValueJson.h"
#include "mesh/l4/shared/L4ProtocolIds.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"
#include "mesh/testing/mesh_test_harness.h"
#include "mesh/testing/raw_json_exchange.h"

#include <gtest/gtest.h>

#include <memory>
#include <set>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

TEST(MediaRelayIdsTest, AnIdIsItsPrefixAndSixteenRandomBytesInHex) {
  std::set<std::string> seen;
  for (int i = 0; i < 64; ++i) {
    const std::string id = NewMediaRelayId("q-");
    ASSERT_EQ(id.size(), 2u + 32u) << id;
    EXPECT_EQ(id.substr(0, 2), "q-");
    EXPECT_EQ(id.find_first_not_of("0123456789abcdef", 2), std::string::npos) << id;
    EXPECT_TRUE(seen.insert(id).second) << "no two alike";
  }
}

class MediaRelayGuessedQuoteTest : public ::testing::Test {
protected:
  void SetUp() override {
    auto created = test::AmpMeshHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
    h_ = std::move(*created);
    ASSERT_TRUE(static_cast<bool>(h_->runtime_a->RegisterEndpoint("hop", h_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(h_->runtime_b->RegisterEndpoint("client", h_->ma_a)));
  }

  common::Object Ask(const std::string& request) {
    const test::RawJsonReplies replies = test::RawJsonExchange(
        *h_->runtime_a, [this] { h_->PumpBoth(); }, "hop", kMediaRelayProtocolId, {request}, 1, 2000,
        pp::amp::MediaRelayClientChannelPolicy());
    EXPECT_EQ(replies.frames.size(), 1u) << request;
    auto root = replies.frames.empty() ? std::nullopt : common::TryParseObject(replies.frames.front());
    return root ? *root : common::Object{};
  }

  std::unique_ptr<test::AmpMeshHarness> h_;
};

TEST_F(MediaRelayGuessedQuoteTest, AGuessedQuoteIdIsRefusedAndTheQuoteStaysItsHolders) {
  MediaRelayServer hop(*h_->runtime_b);
  hop.Start();

  const common::Object quoted = Ask(R"({"v":1,"op":"quote","call_id":"call-a","participants":2})");
  ASSERT_TRUE(quoted.getIf<bool>("ok").value_or(false));
  const std::string quote_id = quoted.getString("quote_id").value_or("");
  ASSERT_EQ(quote_id.size(), 2u + 32u) << quote_id;

  // What a count gave (the first quotes of a process, and the ids beside them): none is a quote.
  for (const char* guess : {"q0", "q1", "q2", "q3", "q-1", "q-0"}) {
    const common::Object refused = Ask(std::string(R"({"v":1,"op":"accept","quote_id":")") + guess + "\"}");
    EXPECT_FALSE(refused.getIf<bool>("ok").value_or(true)) << guess;
    EXPECT_EQ(refused.getString("code").value_or(""), MediaRelayRefusalWire(MediaRelayRefusal::UnknownQuote)) << guess;
  }

  const common::Object accepted = Ask(R"({"v":1,"op":"accept","quote_id":")" + quote_id + "\"}");
  EXPECT_TRUE(accepted.getIf<bool>("ok").value_or(false)) << "the holder's quote is still there";
  const std::string token = accepted.getString("session_token").value_or("");
  EXPECT_EQ(token.size(), 2u + 32u) << token;
  EXPECT_EQ(token.substr(0, 2), "s-");
  hop.Stop();
}

} // namespace
} // namespace pp::mesh
