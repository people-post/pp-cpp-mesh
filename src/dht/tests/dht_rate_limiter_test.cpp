#include "mesh/dht/DhtRateLimiter.h"

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <thread>

namespace pp::mesh {
namespace {

TEST(DhtRateLimiterTest, AllowsUntilWindowCap) {
  DhtRateLimiter limiter(3, 60);
  EXPECT_TRUE(limiter.Allow("peer-a"));
  EXPECT_TRUE(limiter.Allow("peer-a"));
  EXPECT_TRUE(limiter.Allow("peer-a"));
  EXPECT_FALSE(limiter.Allow("peer-a"));
  EXPECT_TRUE(limiter.Allow("peer-b"));
}

// The window is the steady clock it is handed: a peer at its limit is allowed again once the window has passed.
TEST(DhtRateLimiterTest, TheWindowIsTheHandedClock) {
  int64_t now_ms = 5000;
  DhtRateLimiter limiter(2, 60, DhtClocks{.steady_ms = [&now_ms] { return now_ms; }});
  EXPECT_TRUE(limiter.Allow("p"));
  EXPECT_TRUE(limiter.Allow("p"));
  EXPECT_FALSE(limiter.Allow("p"));
  now_ms += 59'000;
  EXPECT_FALSE(limiter.Allow("p")) << "still inside the window";
  now_ms += 2'000;
  EXPECT_TRUE(limiter.Allow("p")) << "the window passed";
}

TEST(DhtRateLimiterTest, EmptyPeerSharesBucket) {
  DhtRateLimiter limiter(1, 60);
  EXPECT_TRUE(limiter.Allow(""));
  EXPECT_FALSE(limiter.Allow(""));
}

// Peers with no op left in the window are dropped (every peer id ever seen used to keep an entry).
TEST(DhtRateLimiterTest, IdlePeersAreDropped) {
  int64_t now_ms = 0;
  DhtRateLimiter limiter(1000, 1, DhtClocks{.steady_ms = [&now_ms] { return now_ms; }});
  for (int i = 0; i < 300; ++i) {
    EXPECT_TRUE(limiter.Allow("peer-" + std::to_string(i)));
  }
  EXPECT_GE(limiter.TrackedPeers(), 44u); // the first sweep ran at 256 grants, all still in window
  now_ms += 1100;                         // everyone leaves the window
  for (size_t i = 0; i < DhtRateLimiter::kSweepEveryGrants; ++i) {
    EXPECT_TRUE(limiter.Allow("active"));
  }
  EXPECT_EQ(limiter.TrackedPeers(), 1u);
}

} // namespace
} // namespace pp::mesh
