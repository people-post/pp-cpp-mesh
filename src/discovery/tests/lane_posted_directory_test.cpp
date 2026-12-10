#include "mesh/discovery/AmpDirectoryProtocol.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <optional>
#include <thread>

// The hub asks the directory for mesh nodes from its own thread: posted onto the io lane, where its link calls belong,
// never waiting for its turn (pp-browser #816, step 5c). (The DHT's twin: dht/tests.)

namespace pp::mesh {
namespace {

/** While it lives, another thread holds the io lane (a drive turn that does not end). */
class LaneHeld {
public:
  explicit LaneHeld(pp::amp::AmpRuntime& runtime) {
    thread_ = std::thread([&runtime, this] {
      runtime.WithIoLock([this] {
        holding_.set_value();
        let_go_.get_future().wait();
      });
    });
    holding_.get_future().wait();
  }
  ~LaneHeld() {
    let_go_.set_value();
    thread_.join();
  }

private:
  std::promise<void> holding_;
  std::promise<void> let_go_;
  std::thread thread_;
};

TEST(LanePostedDirectoryTest, ADirectoryListNeverWaitsForTheLaneAndStillAnswers) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  AmpDirectoryProtocol directory(*harness.runtime_a);
  directory.Start();
  std::optional<bool> listed;
  {
    LaneHeld held(*harness.runtime_a);
    auto asked = std::async(std::launch::async, [&] {
      directory.ListMeshNodesAsync([&](AmpDirectoryProtocol::ListRoe result) { listed = static_cast<bool>(result); });
    });
    ASSERT_EQ(asked.wait_for(std::chrono::seconds(1)), std::future_status::ready) << "a lookup waited for the lane";
    EXPECT_FALSE(listed.has_value()) << "posted: it runs on the lane";
  }
  harness.PumpBoth();
  ASSERT_TRUE(listed.has_value()) << "it answered once the lane was free";
  EXPECT_FALSE(*listed) << "no directory peers configured";
}

// Every callback the mesh takes is answered exactly once (v11.4.1): a request still queued on the lane when the
// directory stops answers NotStarted at the stop — it was dropped unanswered before.
TEST(LanePostedDirectoryTest, ARequestStillQueuedWhenTheDirectoryStopsAnswersNotStartedOnce) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  AmpDirectoryProtocol directory(*harness.runtime_a);
  directory.Start();
  int answers = 0;
  std::optional<AmpDirectoryProtocol::Err> code;
  directory.ListMeshNodesAsync([&](AmpDirectoryProtocol::ListRoe result) {
    ++answers;
    code = result ? AmpDirectoryProtocol::Err::Ok : result.error().GetCode();
  });
  EXPECT_EQ(answers, 0) << "posted: it waits for the lane";
  directory.Stop();
  EXPECT_EQ(answers, 1) << "the stop answered it";
  EXPECT_EQ(code, AmpDirectoryProtocol::Err::NotStarted);
  for (int i = 0; i < 20; ++i) {
    harness.PumpBoth();
  }
  EXPECT_EQ(answers, 1) << "not run against a stopped directory, nor answered again";
}

// The same for a request in flight: its query peer never answers (its runtime is not driven), so only the stop can.
TEST(LanePostedDirectoryTest, ARequestInFlightWhenTheDirectoryStopsAnswersNotStartedOnce) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  ASSERT_TRUE(static_cast<bool>(harness.runtime_a->RegisterEndpoint("seed", harness.ma_b)));
  AmpDirectoryProtocol directory(*harness.runtime_a);
  AmpDirectoryProtocolConfig config;
  config.local_peer_id = harness.peer_id_a;
  config.query_peer_keys = {"seed"};
  directory.Configure(config);
  directory.Start();
  int answers = 0;
  std::optional<AmpDirectoryProtocol::Err> code;
  directory.ListMeshNodesAsync([&](AmpDirectoryProtocol::ListRoe result) {
    ++answers;
    code = result ? AmpDirectoryProtocol::Err::Ok : result.error().GetCode();
  });
  for (int i = 0; i < 5; ++i) { // A alone: the request runs and dials B, who never answers
    harness.clock->Advance(1);
    harness.runtime_a->Pump();
    harness.runtime_a->Tick();
  }
  EXPECT_EQ(answers, 0) << "in flight";
  directory.Stop();
  EXPECT_EQ(answers, 1) << "the stop answered it";
  EXPECT_EQ(code, AmpDirectoryProtocol::Err::NotStarted);
  harness.PumpUntil([] { return false; }, 200); // the dial now settles: its answer finds the request answered
  EXPECT_EQ(answers, 1);
}

// A request made while the directory is stopped answers NotStarted at once, on the caller.
TEST(LanePostedDirectoryTest, ARequestWhileStoppedAnswersAtOnce) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  AmpDirectoryProtocol directory(*harness.runtime_a);
  int answers = 0;
  directory.ListMeshNodesAsync([&](AmpDirectoryProtocol::ListRoe result) {
    ++answers;
    EXPECT_FALSE(result);
  });
  EXPECT_EQ(answers, 1) << "never started";
  directory.Start();
  directory.Stop();
  directory.ListMeshNodesAsync([&](AmpDirectoryProtocol::ListRoe) { ++answers; });
  EXPECT_EQ(answers, 2) << "stopped";
}

} // namespace
} // namespace pp::mesh
