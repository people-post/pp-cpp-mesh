#include "mesh/l4/media_relay/MediaRelayDataRepair.h"
#include "mesh/l4/shared/MediaFrame.h"
#include "mesh/shared/LaneFramePoster.h"

#include <gtest/gtest.h>

#include <memory>
#include <vector>

namespace pp::mesh {
namespace {

MediaRelayDataWindow::Body Bytes(const size_t n) {
  return std::make_shared<const std::vector<uint8_t>>(n, 0x5a);
}

// The data track's frames (pp-specs traffic-classes TC009): Forward (never dropped stale), Interactive, their own queue.
TEST(MediaRelayDataRepairTest, DataFramesAreForwardInteractiveInTheirOwnQueue) {
  EXPECT_EQ(MediaChannelTypeFor(DataChannel(0)), MediaChannelType::Forward);
  EXPECT_EQ(MediaTrafficClassOf(DataChannel(4), MediaChannelType::Forward), pp::amp::TrafficClass::Interactive);
  EXPECT_EQ(MediaTrafficClassOf(kMediaChannelAudio, MediaChannelType::Forward), pp::amp::TrafficClass::Audio);
  EXPECT_EQ(MediaTrafficClassOf(VideoChannel(1), MediaChannelType::LatestLossy), pp::amp::TrafficClass::LiveVideo);
  EXPECT_EQ(MediaLaneQueueOf(DataChannel(1), true), MediaLaneQueue::Data);
  EXPECT_EQ(MediaLaneQueueOf(kMediaChannelAudio, true), MediaLaneQueue::Audio);
  EXPECT_EQ(MediaLaneQueueOf(VideoChannel(1), false), MediaLaneQueue::Video);
}

TEST(MediaRelayDataRepairTest, TheWindowFindsWhatItHoldsByStreamChannelAndSeq) {
  MediaRelayDataPolicy policy;
  MediaRelayDataWindow window;
  window.Add(7, DataChannel(0), 1, Bytes(10), 1000, policy);
  window.Add(7, DataChannel(0), 2, Bytes(10), 1001, policy);
  window.Add(7, DataChannel(1), 2, Bytes(11), 1002, policy);
  EXPECT_TRUE(window.Publishes(7));
  EXPECT_FALSE(window.Publishes(8));
  ASSERT_NE(window.Find(7, DataChannel(1), 2, 1003, policy), nullptr);
  EXPECT_EQ(window.Find(7, DataChannel(1), 2, 1003, policy)->size(), 11u) << "channel 1's, not channel 0's seq 2";
  EXPECT_EQ(window.Find(7, DataChannel(0), 3, 1003, policy), nullptr) << "never held";
  EXPECT_EQ(window.Find(8, DataChannel(0), 1, 1003, policy), nullptr) << "another stream";
}

// Kept for the policy's age, within its bytes per seat: the oldest go first.
TEST(MediaRelayDataRepairTest, TheWindowKeepsItsAgeAndItsBudget) {
  MediaRelayDataPolicy policy;
  policy.window_ms = 1000;
  policy.window_bytes_per_seat = 100;
  MediaRelayDataWindow window;
  window.Add(1, DataChannel(0), 1, Bytes(40), 0, policy);
  window.Add(1, DataChannel(0), 2, Bytes(40), 10, policy);
  window.Add(1, DataChannel(0), 3, Bytes(40), 20, policy); // 120 B: seq 1 goes
  EXPECT_EQ(window.Frames(), 2u);
  EXPECT_EQ(window.Bytes(), 80u);
  EXPECT_EQ(window.Find(1, DataChannel(0), 1, 20, policy), nullptr);
  EXPECT_NE(window.Find(1, DataChannel(0), 2, 20, policy), nullptr);
  EXPECT_EQ(window.Find(1, DataChannel(0), 2, 1011, policy), nullptr) << "older than the window";
  window.Add(1, DataChannel(0), 4, Bytes(40), 1500, policy); // past the age: 2 and 3 go
  EXPECT_EQ(window.Frames(), 1u);
  window.Add(1, DataChannel(0), 5, Bytes(101), 1500, policy);
  EXPECT_EQ(window.Find(1, DataChannel(0), 5, 1500, policy), nullptr) << "a frame over the whole budget is not kept";
}

TEST(MediaRelayDataRepairTest, RepairSeqsRoundTripBoundedAndValid) {
  std::vector<uint32_t> many;
  for (uint32_t i = 1; i <= 100; ++i) {
    many.push_back(i);
  }
  common::Object json;
  json.set("seqs", RepairSeqsToJson(many));
  const auto back = RepairSeqsFromJson(json);
  ASSERT_EQ(back.size(), kMediaRelayMaxRepairSeqs);
  EXPECT_EQ(back.front(), 1u);
  EXPECT_EQ(back.back(), 64u);
  common::Object odd;
  odd.set("seqs", common::makeArray({common::Value(int64_t{0}), common::Value(int64_t{-3}), common::Value(int64_t{5}),
                                     common::Value(std::string("x"))}));
  EXPECT_EQ(RepairSeqsFromJson(odd), std::vector<uint32_t>{5}) << "only nonzero u32s";
  EXPECT_TRUE(RepairSeqsFromJson(common::Object{}).empty());
}

} // namespace
} // namespace pp::mesh
