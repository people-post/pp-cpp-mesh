#include "mesh/l4/media_relay/MediaRelaySeat.h"
#include "mesh/l4/media_relay/MediaRelaySeatKeys.h"

#include "crypto/Hkdf.h"
#include "crypto/Sha256.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <vector>

namespace pp::mesh {
namespace {

using namespace std::chrono_literals;
using Clock = MediaRelaySeatKeys::Clock;

constexpr std::string_view kRelay = "12D3KooWRelayPeerIdForTheseTestsOnly";

std::span<const uint8_t> Bytes(const std::string_view text) {
  return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

MediaRelayKeyId Id(const uint8_t n) {
  MediaRelayKeyId id{};
  id.fill(n);
  return id;
}

MediaRelaySeatKey Key(const uint8_t n) {
  std::vector<uint8_t> bytes(kMediaRelaySeatKeyBytes, n);
  return std::move(*MediaRelaySeatKey::CopyOf(bytes));
}

// The name is the contract's derivation, written out here from its text (not from the code under test): HKDF-SHA256,
// salt "pp-mesh media-relay name v2", ikm the session id, info lp(peer). pp-specs' frozen vectors are read in
// media_relay_seat_vectors_test.cpp.
TEST(MediaRelaySeatTest, TheNameIsTheContractsDerivationAndBoundToTheRelay) {
  const std::string session = "call:7d0b5d8e-2f0c-4a43-9a51-0c6a7c1d2e3f";
  auto name = MediaRelayNameAt(session, kRelay);
  ASSERT_TRUE(name) << name.error().message;

  std::vector<uint8_t> info = {0, static_cast<uint8_t>(kRelay.size())};
  info.insert(info.end(), kRelay.begin(), kRelay.end());
  MediaRelayName expected{};
  ASSERT_TRUE(crypto::HkdfSha256(Bytes("pp-mesh media-relay name v2"), Bytes(session), info, expected));
  EXPECT_EQ(*name, expected);

  auto elsewhere = MediaRelayNameAt(session, "12D3KooWAnotherRelay");
  ASSERT_TRUE(elsewhere);
  EXPECT_NE(*elsewhere, *name) << "a name at one relay names nothing at another";
  auto other_session = MediaRelayNameAt("call:another", kRelay);
  ASSERT_TRUE(other_session);
  EXPECT_NE(*other_session, *name);

  EXPECT_FALSE(MediaRelayNameAt("", kRelay));
  EXPECT_FALSE(MediaRelayNameAt(session, ""));
  EXPECT_FALSE(MediaRelayNameAt(session, std::string(65536, 'a')));
}

TEST(MediaRelaySeatTest, AKeysIdIsTheContractsHashAndTellsKeysApart) {
  const MediaRelaySeatKey key = Key(0x42);
  crypto::Sha256 hash;
  hash.Update(Bytes("pp-mesh media-relay key id v2"));
  hash.Update(key.View());
  const auto digest = hash.Final();
  MediaRelayKeyId expected{};
  std::copy_n(digest.begin(), expected.size(), expected.begin());
  EXPECT_EQ(MediaRelayKeyIdOf(key), expected);
  EXPECT_NE(MediaRelayKeyIdOf(Key(0x43)), expected);
}

TEST(MediaRelaySeatTest, WireTextRoundTripsAndRefusesOtherSizes) {
  auto name = MediaRelayNameAt("call:x", kRelay);
  ASSERT_TRUE(name);
  const std::string text = MediaRelayNameText(*name);
  EXPECT_EQ(text.find('='), std::string::npos) << "no padding";
  auto back = MediaRelayNameFromText(text);
  ASSERT_TRUE(back);
  EXPECT_EQ(*back, *name);
  EXPECT_FALSE(MediaRelayNameFromText(text.substr(1)));
  EXPECT_FALSE(MediaRelayNameFromText(""));
  EXPECT_FALSE(MediaRelayNameFromText(text + "="));

  const MediaRelaySeatKey key = Key(0x07);
  std::string key_text = MediaRelaySeatKeyText(key);
  auto key_back = MediaRelaySeatKeyFromText(key_text);
  ASSERT_TRUE(key_back);
  EXPECT_TRUE(key_back->View().size() == kMediaRelaySeatKeyBytes &&
              std::equal(key_back->View().begin(), key_back->View().end(), key.View().begin()));
  EXPECT_FALSE(MediaRelaySeatKeyFromText(text)) << "16 bytes are a name, not a key";
  EXPECT_FALSE(MediaRelaySeatKeyFromText("not base64url!"));
}

TEST(MediaRelaySeatKeysTest, AKeyMovedPastStaysLiveForTheGraceThenGoes) {
  const Clock::time_point t0{};
  MediaRelaySeatKeys seat(Id(1));
  EXPECT_TRUE(seat.IsLive(Id(1), t0));
  EXPECT_EQ(seat.Key(Id(2), t0), MediaRelaySeatKeys::KeyResult::Moved);
  EXPECT_EQ(seat.Current(), Id(2));
  EXPECT_TRUE(seat.IsLive(Id(1), t0 + kMediaRelayKeyGrace - 1ms));
  EXPECT_FALSE(seat.IsLive(Id(1), t0 + kMediaRelayKeyGrace));
  ASSERT_TRUE(seat.NextExpiry().has_value());
  EXPECT_EQ(*seat.NextExpiry(), t0 + kMediaRelayKeyGrace);
  EXPECT_FALSE(seat.Expire(t0 + kMediaRelayKeyGrace - 1ms));
  EXPECT_TRUE(seat.Expire(t0 + kMediaRelayKeyGrace));
  EXPECT_FALSE(seat.NextExpiry().has_value());
}

TEST(MediaRelaySeatKeysTest, KeysOnlyGoForward) {
  const Clock::time_point t0{};
  MediaRelaySeatKeys seat(Id(1));
  EXPECT_EQ(seat.Key(Id(1), t0), MediaRelaySeatKeys::KeyResult::Same);
  ASSERT_EQ(seat.Key(Id(2), t0), MediaRelaySeatKeys::KeyResult::Moved);
  EXPECT_EQ(seat.Key(Id(1), t0 + 1s), MediaRelaySeatKeys::KeyResult::Past) << "a key moved past does not come back";
  EXPECT_EQ(seat.Current(), Id(2));
  // Long after its grace, still past: a seat remembers the keys it moved past.
  EXPECT_EQ(seat.Key(Id(1), t0 + 10 * kMediaRelayKeyGrace), MediaRelaySeatKeys::KeyResult::Past);
  for (uint8_t n = 3; n < 3 + kMediaRelayMovedPastKeysPerSeat - 1; ++n) {
    ASSERT_EQ(seat.Key(Id(n), t0 + 1s), MediaRelaySeatKeys::KeyResult::Moved);
  }
  EXPECT_EQ(seat.Key(Id(1), t0 + 1s), MediaRelaySeatKeys::KeyResult::Past) << "64 moved past are kept";
}

TEST(MediaRelaySeatKeysTest, AtMostFourKeysAreLiveTheOldestGoingFirst) {
  const Clock::time_point t0{};
  MediaRelaySeatKeys seat(Id(1));
  for (uint8_t n = 2; n <= 5; ++n) {
    ASSERT_EQ(seat.Key(Id(n), t0), MediaRelaySeatKeys::KeyResult::Moved);
  }
  EXPECT_FALSE(seat.IsLive(Id(1), t0)) << "the fifth key pushed the oldest out";
  for (uint8_t n = 2; n <= 5; ++n) {
    EXPECT_TRUE(seat.IsLive(Id(n), t0)) << int{n};
  }
}

TEST(MediaRelaySeatKeysTest, TwoSeatsAreLinkedWhileSomeKeyIsLiveForBoth) {
  const Clock::time_point t0{};
  MediaRelaySeatKeys a(Id(1));
  MediaRelaySeatKeys b(Id(1));
  MediaRelaySeatKeys stranger(Id(9));
  EXPECT_TRUE(MediaRelaySeatKeys::Linked(a, b, t0));
  EXPECT_FALSE(MediaRelaySeatKeys::Linked(a, stranger, t0));

  // A moves on: still linked to B through its old key, for the grace.
  ASSERT_EQ(a.Key(Id(2), t0), MediaRelaySeatKeys::KeyResult::Moved);
  EXPECT_TRUE(MediaRelaySeatKeys::Linked(a, b, t0 + 1s));
  EXPECT_TRUE(MediaRelaySeatKeys::Linked(b, a, t0 + 1s)) << "both ways";
  EXPECT_FALSE(MediaRelaySeatKeys::Linked(a, b, t0 + kMediaRelayKeyGrace)) << "B never moved: cut off after G";

  // B follows within the grace: linked on the new key whatever the old one does.
  MediaRelaySeatKeys c(Id(1));
  ASSERT_EQ(c.Key(Id(2), t0 + 5s), MediaRelaySeatKeys::KeyResult::Moved);
  EXPECT_TRUE(MediaRelaySeatKeys::Linked(a, c, t0 + 10 * kMediaRelayKeyGrace));

  // A key a seat moved past is not a link once its grace ended, even if the other holds it as current.
  MediaRelaySeatKeys old_holder(Id(1));
  EXPECT_FALSE(MediaRelaySeatKeys::Linked(old_holder, a, t0 + kMediaRelayKeyGrace));
}

} // namespace
} // namespace pp::mesh
