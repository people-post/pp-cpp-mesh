// MinuteCounts: how many times a key did something this minute (the circuit relay's new targets, the punch target's
// offers).

#include "mesh/shared/MinuteCounts.h"

#include <gtest/gtest.h>

#include <chrono>

namespace pp::mesh {
namespace {

using Clock = std::chrono::steady_clock;

const Clock::time_point kStart = Clock::time_point{} + std::chrono::hours(1);

TEST(MinuteCountsTest, AKeyHasItsLimitAMinuteThenAgain) {
  MinuteCounts counts(16);
  for (int i = 0; i < 3; ++i) {
    EXPECT_TRUE(counts.Take("a", 3, kStart + std::chrono::seconds(i)));
  }
  EXPECT_FALSE(counts.Take("a", 3, kStart + std::chrono::seconds(59))) << "its fourth in the minute";
  EXPECT_TRUE(counts.Take("b", 3, kStart + std::chrono::seconds(59))) << "keys apart";
  EXPECT_TRUE(counts.Take("a", 3, kStart + std::chrono::seconds(60))) << "the minute from its first is over";
  EXPECT_TRUE(counts.Take("a", 3, kStart + std::chrono::seconds(61)));
  EXPECT_TRUE(counts.Take("a", 3, kStart + std::chrono::seconds(62)));
  EXPECT_FALSE(counts.Take("a", 3, kStart + std::chrono::seconds(63))) << "its new minute has its limit too";
  EXPECT_FALSE(counts.Allows("c", 0, kStart)) << "a limit of none";
}

TEST(MinuteCountsTest, ARefusalCountsNothingAndAForgottenKeyStartsAgain) {
  MinuteCounts counts(16);
  EXPECT_TRUE(counts.Take("a", 1, kStart));
  EXPECT_FALSE(counts.Take("a", 1, kStart));
  EXPECT_FALSE(counts.Take("a", 1, kStart + std::chrono::seconds(30)));
  EXPECT_TRUE(counts.Take("a", 1, kStart + std::chrono::seconds(60))) << "the refusals did not move its window";
  counts.Forget("a");
  EXPECT_TRUE(counts.Take("a", 1, kStart + std::chrono::seconds(61)));
}

TEST(MinuteCountsTest, PastItsKeysOverMinutesGoAndCurrentOnesStay) {
  MinuteCounts counts(2);
  EXPECT_TRUE(counts.Take("old", 1, kStart));
  EXPECT_TRUE(counts.Take("new", 1, kStart + std::chrono::seconds(50)));
  EXPECT_TRUE(counts.Take("newer", 1, kStart + std::chrono::seconds(55)));
  EXPECT_TRUE(counts.Take("third", 1, kStart + std::chrono::seconds(70))) << "prunes: old's minute is over";
  EXPECT_FALSE(counts.Take("new", 1, kStart + std::chrono::seconds(70))) << "a current one is kept";
}

} // namespace
} // namespace pp::mesh
