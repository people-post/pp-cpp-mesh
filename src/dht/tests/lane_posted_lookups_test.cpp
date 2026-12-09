#include "mesh/dht/AmpDhtProtocol.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <optional>
#include <thread>

// The hub asks the DHT for a peer from its own thread: posted onto the io lane, where its state and link calls belong,
// never waiting for its turn (pp-browser #816, step 5c). (The directory's twin: discovery/tests.)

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

TEST(LanePostedLookupsTest, AFindPeerNeverWaitsForTheLaneAndStillAnswers) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  AmpDhtProtocol dht(*harness.runtime_a);
  dht.Start();
  std::optional<bool> found;
  {
    LaneHeld held(*harness.runtime_a);
    auto asked = std::async(std::launch::async, [&] {
      dht.FindPeer("someone", [&](AmpDhtProtocol::FindPeerRoe result) { found = static_cast<bool>(result); });
    });
    ASSERT_EQ(asked.wait_for(std::chrono::seconds(1)), std::future_status::ready) << "a lookup waited for the lane";
    EXPECT_FALSE(found.has_value()) << "posted: it runs on the lane";
  }
  harness.PumpBoth();
  ASSERT_TRUE(found.has_value()) << "it answered once the lane was free";
  EXPECT_FALSE(*found) << "nobody to ask";
}

// Every callback the mesh takes is answered exactly once (v11.4.1): a lookup still queued on the lane when the DHT
// stops answers NotStarted at the stop — it was dropped unanswered before.
TEST(LanePostedLookupsTest, ALookupStillQueuedWhenTheDhtStopsAnswersNotStartedOnce) {
  auto created = test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& harness = **created;
  AmpDhtProtocol dht(*harness.runtime_a);
  dht.Start();
  int answers = 0;
  std::optional<AmpDhtProtocol::Err> code;
  dht.FindPeer("someone", [&](AmpDhtProtocol::FindPeerRoe result) {
    ++answers;
    code = result ? AmpDhtProtocol::Err::Ok : result.error().GetCode();
  });
  EXPECT_EQ(answers, 0) << "posted: it waits for the lane";
  dht.Stop();
  EXPECT_EQ(answers, 1) << "the stop answered it";
  EXPECT_EQ(code, AmpDhtProtocol::Err::NotStarted);
  for (int i = 0; i < 20; ++i) {
    harness.PumpBoth();
  }
  EXPECT_EQ(answers, 1) << "not run against a stopped DHT, nor answered again";
}

} // namespace
} // namespace pp::mesh
