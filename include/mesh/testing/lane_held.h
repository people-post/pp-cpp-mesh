#pragma once

#include "amp/link/AmpRuntime.h"
#include "amp/link/IoLaneMutex.h"

#include <chrono>
#include <future>
#include <thread>
#include <utility>

namespace pp::mesh::test {

/**
 * While it lives, another thread holds `runtime`'s io lane: a turn that does not end (one waiting for the UI's lock).
 * What a test needs to show that a call never waits for the lane's turn (docs/THREADING.md).
 */
class LaneHeld {
public:
  explicit LaneHeld(pp::amp::AmpRuntime& runtime) {
    thread_ = std::thread([&runtime, this] {
      pp::amp::IoLaneMutex::DriverScope driving; // a turn: not an off-lane wait of its own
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
  LaneHeld(const LaneHeld&) = delete;
  LaneHeld& operator=(const LaneHeld&) = delete;

private:
  std::promise<void> holding_;
  std::promise<void> let_go_;
  std::thread thread_;
};

/**
 * Runs `call` on its own thread while the lane is held, and says whether it answered within `within` (a call that
 * waits for the turn answers only once the lane is let go). `answer` gets what it returned either way.
 */
template <typename Call, typename Answer>
bool AnswersWhileTheLaneIsHeld(pp::amp::AmpRuntime& runtime, Call call, Answer& answer,
                               const std::chrono::milliseconds within = std::chrono::seconds(5)) {
  std::future<Answer> asked;
  bool in_time = false;
  {
    const LaneHeld held(runtime);
    asked = std::async(std::launch::async, std::move(call));
    in_time = asked.wait_for(within) == std::future_status::ready;
  }
  answer = asked.get();
  return in_time;
}

} // namespace pp::mesh::test
