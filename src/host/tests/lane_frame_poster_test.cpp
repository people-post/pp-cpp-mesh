#include "mesh/shared/LaneFramePoster.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <string>
#include <thread>
#include <vector>

// pp-browser #816, step 4: a media frame from the capture thread is posted to the io lane, never waits for a turn; at
// most `cap` wait, past it a frame is refused at once.

namespace pp::mesh {
namespace {

TEST(LaneFramePosterTest, FramesArePostedInOrderAndPastTheCapRefusedAtOnce) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  auto& runtime = *harness.runtime_a;
  LaneFramePoster poster(3);
  std::vector<int> sent;
  std::promise<void> holding;
  std::promise<void> let_go;
  std::thread lane([&] {
    runtime.WithIoLock([&] {
      holding.set_value();
      let_go.get_future().wait(); // a drive turn that does not end
    });
  });
  holding.get_future().wait();
  auto posted = std::async(std::launch::async, [&] {
    std::vector<bool> taken;
    for (int i = 0; i < 4; ++i) {
      taken.push_back(poster.Post(runtime, [&sent, i] {
        sent.push_back(i);
        return true;
      }));
    }
    return taken;
  });
  const bool returned = posted.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
  let_go.set_value();
  lane.join();
  ASSERT_TRUE(returned) << "a frame waited for the lane";
  EXPECT_EQ(posted.get(), (std::vector<bool>{true, true, true, false})) << "the fourth is past the cap";
  EXPECT_EQ(poster.Waiting(), 3u);
  harness.PumpBoth();
  EXPECT_EQ(sent, (std::vector<int>{0, 1, 2})) << "sent in order once the lane was free";
  EXPECT_EQ(poster.Waiting(), 0u);
  EXPECT_TRUE(poster.Post(runtime, [] { return true; })) << "room again";
}

TEST(LaneFramePosterTest, OnTheLaneAFrameGoesAtOnceAndARefusalIsSaid) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  auto& runtime = *harness.runtime_a;
  LaneFramePoster poster;
  std::vector<bool> taken;
  runtime.PostToIo([&] {
    taken.push_back(poster.Post(runtime, [] { return true; }));
    taken.push_back(poster.Post(runtime, [] { return false; })); // the session's queue is full
  });
  harness.PumpBoth();
  EXPECT_EQ(taken, (std::vector<bool>{true, false}));
  EXPECT_EQ(poster.Waiting(), 0u);
}

TEST(LaneFramePosterTest, AFrameARuntimeDropsIsCountedOut) {
  LaneFramePoster poster(2);
  {
    auto created = test::AmpMeshHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
    auto& harness = **created;
    EXPECT_TRUE(poster.Post(*harness.runtime_a, [] { return true; }));
    EXPECT_EQ(poster.Waiting(), 1u);
    harness.runtime_a->Stop(); // drops what waits
  }
  EXPECT_EQ(poster.Waiting(), 0u) << "a dropped frame does not hold a place";
}

// pp-specs traffic-classes TC014: audio and video wait apart, each with its own cap, and audio goes first.
TEST(LaneFramePosterTest, AudioAndVideoWaitApartAndAudioGoesFirst) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  auto& runtime = *harness.runtime_a;
  MediaLanePosters posters(2);
  std::vector<std::string> sent;
  std::promise<void> holding;
  std::promise<void> let_go;
  std::thread lane([&] {
    runtime.WithIoLock([&] {
      holding.set_value();
      let_go.get_future().wait();
    });
  });
  holding.get_future().wait();
  auto posted = std::async(std::launch::async, [&] {
    std::vector<bool> taken;
    for (int i = 0; i < 3; ++i) { // a burst of video past its cap
      taken.push_back(posters.Post(runtime, false, [&sent] {
        sent.push_back("video");
        return true;
      }));
    }
    taken.push_back(posters.Post(runtime, true, [&sent] {
      sent.push_back("audio");
      return true;
    }));
    return taken;
  });
  const bool returned = posted.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
  let_go.set_value();
  lane.join();
  ASSERT_TRUE(returned);
  EXPECT_EQ(posted.get(), (std::vector<bool>{true, true, false, true})) << "video's burst never takes audio's place";
  EXPECT_EQ(posters.AudioWaiting(), 1u);
  EXPECT_EQ(posters.VideoWaiting(), 2u);
  harness.PumpBoth();
  EXPECT_EQ(sent, (std::vector<std::string>{"audio", "video", "video"}));
  EXPECT_EQ(posters.Waiting(), 0u);
}

} // namespace
} // namespace pp::mesh
