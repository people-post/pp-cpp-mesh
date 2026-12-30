#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>

namespace pp::mesh {

/**
 * A ceiling on asks a host sends of its own accord to keep its routing table true (docs/DHT.md § 4.2b): at most
 * `per_minute` in any 60 s. An ask past it is dropped, not queued. Every such ask takes from the one budget, so
 * together they stay under the ceiling. Thread-safe.
 */
class DhtAskBudget {
public:
  /** The window the ceiling counts in. */
  static constexpr int64_t kWindowMs = 60 * 1000;

  explicit DhtAskBudget(const size_t per_minute) : per_minute_(per_minute) {}

  DhtAskBudget(const DhtAskBudget&) = delete;
  DhtAskBudget& operator=(const DhtAskBudget&) = delete;

  /** One ask may go at `now_ms` (a steady time): fewer than the ceiling went in the 60 s before, and it is counted. */
  bool Take(const int64_t now_ms) {
    std::lock_guard lock(mutex_);
    while (!taken_.empty() && now_ms - taken_.front() >= kWindowMs) {
      taken_.pop_front();
    }
    if (taken_.size() >= per_minute_) {
      return false;
    }
    taken_.push_back(now_ms);
    return true;
  }

  size_t PerMinute() const { return per_minute_; }

private:
  const size_t per_minute_;
  std::mutex mutex_;
  /** When each ask in the window went, oldest first. */
  std::deque<int64_t> taken_;
};

} // namespace pp::mesh
