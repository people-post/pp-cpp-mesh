#include "mesh/l4/media_relay/MediaRelayPublishers.h"

#include <gtest/gtest.h>

#include <algorithm>

namespace pp::mesh {
namespace {

std::vector<uint32_t> Joined(const std::vector<MediaRelayPublisherEvent>& events) {
  std::vector<uint32_t> out;
  for (const auto& e : events) {
    if (e.joined) {
      out.push_back(e.stream_id);
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}

std::vector<uint32_t> Left(const std::vector<MediaRelayPublisherEvent>& events) {
  std::vector<uint32_t> out;
  for (const auto& e : events) {
    if (!e.joined) {
      out.push_back(e.stream_id);
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}

// The `publishers` op as contracts/media writes it: lists only when they hold something (the full set always), `all`
// only when set; read back the same, ids bounded to u32.
TEST(MediaRelayPublishersTest, TheOpRoundTripsAndReadsOnlyU32Ids) {
  MediaRelayPublishers change;
  change.joined = {7};
  const auto json = MediaRelayPublishersToJson(change);
  EXPECT_EQ(json.getString("op").value_or(""), "publishers");
  EXPECT_EQ(json.getNonNegInt("v").value_or(0), 1);
  EXPECT_EQ(json.getArray("left"), nullptr);
  EXPECT_FALSE(json.getIf<bool>("all").has_value());
  const auto back = MediaRelayPublishersFromJson(json);
  EXPECT_EQ(back.joined, std::vector<uint32_t>{7});
  EXPECT_TRUE(back.left.empty());
  EXPECT_FALSE(back.all);

  MediaRelayPublishers empty_all;
  empty_all.all = true;
  const auto all_json = MediaRelayPublishersToJson(empty_all);
  ASSERT_NE(all_json.getArray("joined"), nullptr) << "an empty full set still says so";
  EXPECT_TRUE(MediaRelayPublishersFromJson(all_json).all);

  common::Object odd;
  odd.set("joined", common::makeArray({common::Value(int64_t{-1}), common::Value(int64_t{1} << 33),
                                       common::Value(std::string("x")), common::Value(int64_t{4})}));
  EXPECT_EQ(MediaRelayPublishersFromJson(odd).joined, std::vector<uint32_t>{4});
}

// A client's set: a change joins and leaves only what changes; a full set replaces it.
TEST(MediaRelayPublishersTest, AFullSetReplacesWhatWasHeldAndAChangeSaysOnlyWhatChanged) {
  std::unordered_set<uint32_t> held;
  MediaRelayPublishers all;
  all.all = true;
  all.joined = {1, 2};
  EXPECT_EQ(Joined(ApplyMediaRelayPublishers(held, all)), (std::vector<uint32_t>{1, 2}));

  MediaRelayPublishers change;
  change.joined = {2, 3};
  change.left = {9};
  const auto events = ApplyMediaRelayPublishers(held, change);
  EXPECT_EQ(Joined(events), std::vector<uint32_t>{3}) << "2 was held already";
  EXPECT_TRUE(Left(events).empty()) << "9 was never held";

  MediaRelayPublishers again;
  again.all = true;
  again.joined = {3, 4};
  const auto replaced = ApplyMediaRelayPublishers(held, again);
  EXPECT_EQ(Left(replaced), (std::vector<uint32_t>{1, 2}));
  EXPECT_EQ(Joined(replaced), std::vector<uint32_t>{4});
  EXPECT_EQ(held, (std::unordered_set<uint32_t>{3, 4}));
}

} // namespace
} // namespace pp::mesh
