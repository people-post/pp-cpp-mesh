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
  explicit LaneHeld(pp::amp::MeshRuntime& runtime) {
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

TEST(LanePostedDirectoryTest, ARequestStillQueuedWhenTheDirectoryStopsIsDropped) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  AmpDirectoryProtocol directory(*harness.runtime_a);
  bool answered = false;
  directory.ListMeshNodesAsync([&](AmpDirectoryProtocol::ListRoe) { answered = true; });
  directory.Stop();
  harness.PumpBoth();
  EXPECT_FALSE(answered) << "dropped, not run against a stopped directory";
}

} // namespace
} // namespace pp::mesh
