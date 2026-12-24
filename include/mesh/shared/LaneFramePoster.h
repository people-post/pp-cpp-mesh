#pragma once

#include "amp/link/AmpGuest.h"
#include "amp/link/AmpRuntime.h"
#include "amp/L3/TrafficClass.h"
#include "amp/link/NamedTask.h"
#include "mesh/types/MediaChannel.h"

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <utility>

namespace pp::mesh {

/**
 * Media frames from a capture or encode thread onto an io-affine channel session, without waiting for the io lane
 * (under the io lock, a slow lane turn held every frame up): the enqueue is posted to the lane, in the
 * order posted. At most `cap` frames wait; past it a frame is refused at once, as a full send queue was, so a stalled
 * lane drops frames rather than piling them up. On the driver's thread the frame is enqueued at once. A poster's frames
 * go to the lane as `tier` says (pp-specs traffic-classes TC014): an audio poster's as tier 1, before the turn's other
 * posts.
 */
class LaneFramePoster {
public:
  static constexpr size_t kDefaultCap = 64;

  explicit LaneFramePoster(size_t cap = kDefaultCap, pp::amp::TrafficTier tier = pp::amp::TrafficTier::Shared)
      : cap_(cap), tier_(tier) {}

  /**
   * `enqueue` (it enqueues the frame on its session and says whether the session took it) on the lane. False when the
   * frame was refused: `cap` frames already wait, or, run at once on the lane, the session refused it.
   */
  bool Post(const pp::amp::AmpGuest& guest, std::function<bool()> enqueue) {
    if (bool took = false; guest.TryRunOnLane([&] { took = enqueue(); })) {
      return took; // on the lane: enqueued at once
    }
    if (waiting_->fetch_add(1, std::memory_order_acq_rel) >= cap_) {
      waiting_->fetch_sub(1, std::memory_order_acq_rel);
      return false;
    }
    // Counted out when the task goes, run or dropped (a runtime that stops drops what waits).
    auto slot = std::make_shared<Slot>(waiting_);
    guest.PostToIo(pp::amp::Named("send a media frame",
                                  [slot = std::move(slot), enqueue = std::move(enqueue)] {
                                    (void)enqueue(); // a session that refuses it fails its channel, as before
                                  }),
                   tier_);
    return true;
  }

  bool Post(pp::amp::AmpRuntime& runtime, std::function<bool()> enqueue) {
    return Post(runtime.Guest(), std::move(enqueue));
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
  pp::amp::TrafficTier tier_;
  std::shared_ptr<std::atomic<size_t>> waiting_ = std::make_shared<std::atomic<size_t>>(0);
};

/** Which of a sender's lane queues a frame waits in (MediaLanePosters). */
enum class MediaLaneQueue : uint8_t { Audio, Video, Data };

/** A frame's queue by its channel: data channels their own, other Forward frames audio's, the rest video's. */
inline MediaLaneQueue MediaLaneQueueOf(const uint16_t channel_id, const bool forward) {
  if (IsDataChannel(channel_id)) {
    return MediaLaneQueue::Data;
  }
  return forward ? MediaLaneQueue::Audio : MediaLaneQueue::Video;
}

/**
 * A sender's audio, video and data frames onto the lane apart (TC014): each with its own cap, audio and data as tier 1,
 * so a burst of video can never get audio refused, nor wait in front of it, and a burst of data messages never crowds
 * audio out of its queue.
 */
class MediaLanePosters {
public:
  explicit MediaLanePosters(size_t cap = LaneFramePoster::kDefaultCap)
      : audio_(cap, pp::amp::TrafficTier::Immediate),
        video_(cap, pp::amp::TrafficTier::Shared),
        data_(cap, pp::amp::TrafficTier::Immediate) {}

  /** LaneFramePoster::Post on the queue of `queue`. */
  bool Post(const pp::amp::AmpGuest& guest, const MediaLaneQueue queue, std::function<bool()> enqueue) {
    return PosterOf(queue).Post(guest, std::move(enqueue));
  }
  bool Post(pp::amp::AmpRuntime& runtime, const MediaLaneQueue queue, std::function<bool()> enqueue) {
    return PosterOf(queue).Post(runtime.Guest(), std::move(enqueue));
  }
  /** On the audio poster (`audio`: a Forward channel's frame) or the video one. */
  bool Post(pp::amp::AmpRuntime& runtime, const bool audio, std::function<bool()> enqueue) {
    return Post(runtime, audio ? MediaLaneQueue::Audio : MediaLaneQueue::Video, std::move(enqueue));
  }

  size_t Waiting() const { return audio_.Waiting() + video_.Waiting() + data_.Waiting(); }
  size_t AudioWaiting() const { return audio_.Waiting(); }
  size_t VideoWaiting() const { return video_.Waiting(); }
  size_t DataWaiting() const { return data_.Waiting(); }

private:
  LaneFramePoster& PosterOf(const MediaLaneQueue queue) {
    return queue == MediaLaneQueue::Audio ? audio_ : queue == MediaLaneQueue::Video ? video_ : data_;
  }

  LaneFramePoster audio_;
  LaneFramePoster video_;
  LaneFramePoster data_;
};

} // namespace pp::mesh
