#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>

namespace pp::mesh {

/** AmpRuntime::PostAfter — Amp-clock delayed work (deadlines / sync windows). */
using MeshIoAfter = std::function<void(std::chrono::milliseconds, std::function<void()>)>;

/**
 * Fire `on_timeout` once if still unsettled at `deadline`.
 * Prefer `io_after` (AmpRuntime::PostAfter) — one Amp-clock timer, no busy PostToIo poll.
 * Else with `post_io`, re-queues until deadline. Never parks: it runs from channel / open callbacks on the lane.
 * (v12: the parks — AmpParkUntil, AmpScheduleWhenChannelOpen — and their io pump are gone; a channel's open is Amp's
 * AwaitChannelOpen, mesh/shared/AmpChannelOpen.h.)
 */
inline void AmpScheduleUntilSettled(const std::function<void(std::function<void()>)>& post_io,
                                    const std::shared_ptr<std::atomic<bool>>& settled,
                                    const std::chrono::steady_clock::time_point deadline,
                                    std::function<void()> on_timeout, const MeshIoAfter& io_after = {}) {
  if (!settled) {
    return;
  }
  if (io_after) {
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    if (remaining.count() <= 0) {
      if (!settled->load(std::memory_order_acquire) && on_timeout) {
        on_timeout();
      }
      return;
    }
    io_after(remaining, [settled, on_timeout = std::move(on_timeout)]() mutable {
      if (!settled->load(std::memory_order_acquire) && on_timeout) {
        on_timeout();
      }
    });
    return;
  }
  if (post_io) {
    // Owned by the posted task, weakly by itself: a strong self-capture was a cycle that leaked `on_timeout`.
    auto poll = std::make_shared<std::function<void()>>();
    *poll = [post_io, settled, deadline, on_timeout = std::move(on_timeout),
             weak_poll = std::weak_ptr<std::function<void()>>(poll)]() mutable {
      if (settled->load(std::memory_order_acquire)) {
        return;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        if (on_timeout) {
          on_timeout();
        }
        return;
      }
      if (auto self = weak_poll.lock()) {
        post_io([self = std::move(self), settled]() {
          if (!settled->load(std::memory_order_acquire)) {
            (*self)();
          }
        });
      }
    };
    post_io([poll]() { (*poll)(); });
    return;
  }
}

} // namespace pp::mesh
