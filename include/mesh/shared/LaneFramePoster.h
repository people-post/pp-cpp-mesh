#pragma once

#include "amp/link/MeshRuntime.h"
#include "amp/link/NamedTask.h"

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <utility>

namespace pp::mesh {

/**
 * Media frames from a capture or encode thread onto an io-affine channel session, without waiting for the io lane
 * (pp-browser #816: under the io lock, a slow lane turn held every frame up): the enqueue is posted to the lane, in the
 * order posted. At most `cap` frames wait; past it a frame is refused at once, as a full send queue was, so a stalled
 * lane drops frames rather than piling them up. On the driver's thread the frame is enqueued at once.
 */
class LaneFramePoster {
public:
  static constexpr size_t kDefaultCap = 64;

  explicit LaneFramePoster(size_t cap = kDefaultCap) : cap_(cap) {}

  /**
   * `enqueue` (it enqueues the frame on its session and says whether the session took it) on the lane. False when the
   * frame was refused: `cap` frames already wait, or, run at once on the lane, the session refused it.
   */
  bool Post(pp::amp::MeshRuntime& runtime, std::function<bool()> enqueue) {
    if (runtime.OnDriverThread()) {
      return runtime.WithIoLock(enqueue);
    }
    if (waiting_->fetch_add(1, std::memory_order_acq_rel) >= cap_) {
      waiting_->fetch_sub(1, std::memory_order_acq_rel);
      return false;
    }
    // Counted out when the task goes, run or dropped (a runtime that stops drops what waits).
    auto slot = std::make_shared<Slot>(waiting_);
    runtime.PostToIo(pp::amp::Named("send a media frame", [slot = std::move(slot), enqueue = std::move(enqueue)] {
      (void)enqueue(); // a session that refuses it fails its channel, as before
    }));
    return true;
  }

  /** Frames posted and not yet sent. */
  size_t Waiting() const { return waiting_->load(std::memory_order_acquire); }

private:
  /** One frame waiting: counted out when the last copy of its task goes. */
  struct Slot {
    explicit Slot(std::shared_ptr<std::atomic<size_t>> w) : waiting(std::move(w)) {}
    ~Slot() { waiting->fetch_sub(1, std::memory_order_acq_rel); }
    Slot(const Slot&) = delete;
    Slot& operator=(const Slot&) = delete;
    std::shared_ptr<std::atomic<size_t>> waiting;
  };

  size_t cap_;
  std::shared_ptr<std::atomic<size_t>> waiting_ = std::make_shared<std::atomic<size_t>>(0);
};

} // namespace pp::mesh
