#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

namespace pp::mesh {

/**
 * How long each entry's peer is held after it was asked for its own record when it linked in (docs/DHT.md § 4.2b): no
 * second ask until its hold ends. A hold starts when the ask goes, at the hold the peer has. An answer that moved
 * nothing doubles that hold, up to `top_ms`; one that moved its entry puts it back to `first_ms`; no answer leaves it.
 * At most `max_peers` are kept: past that, the peer asked longest ago is forgotten (its hold, if it still ran, and how
 * far it had doubled). Thread-safe.
 */
class DhtFollowHolds {
public:
  DhtFollowHolds(const int64_t first_ms, const int64_t top_ms, const size_t max_peers)
      : first_ms_(first_ms), top_ms_(top_ms), max_peers_(max_peers) {}

  DhtFollowHolds(const DhtFollowHolds&) = delete;
  DhtFollowHolds& operator=(const DhtFollowHolds&) = delete;

  /** `peer` was asked less than its hold before `now_ms` (a steady time). */
  bool Held(const std::string& peer, const int64_t now_ms) const {
    std::lock_guard lock(mutex_);
    const auto it = peers_.find(peer);
    return it != peers_.end() && now_ms - it->second.asked_at < it->second.hold_ms;
  }

  /** `peer` is asked at `now_ms`: its hold starts. */
  void Asked(const std::string& peer, const int64_t now_ms) {
    std::lock_guard lock(mutex_);
    auto [it, added] = peers_.try_emplace(peer, Hold{now_ms, first_ms_});
    if (!added) {
      it->second.asked_at = now_ms;
      return;
    }
    if (peers_.size() > max_peers_) {
      const auto oldest = std::min_element(peers_.begin(), peers_.end(), [](const auto& a, const auto& b) {
        return a.second.asked_at < b.second.asked_at;
      });
      if (oldest != it) {
        peers_.erase(oldest);
      }
    }
  }

  /** `peer` answered and its entry did not move: its hold doubles, up to the top. */
  void MovedNothing(const std::string& peer) {
    std::lock_guard lock(mutex_);
    if (const auto it = peers_.find(peer); it != peers_.end()) {
      it->second.hold_ms = std::min(top_ms_, it->second.hold_ms * 2);
    }
  }

  /** `peer`'s answer moved its entry: its hold is the first again. */
  void Moved(const std::string& peer) {
    std::lock_guard lock(mutex_);
    if (const auto it = peers_.find(peer); it != peers_.end()) {
      it->second.hold_ms = first_ms_;
    }
  }

  /** The hold `peer` has (`first_ms` for one not kept). */
  int64_t HoldMs(const std::string& peer) const {
    std::lock_guard lock(mutex_);
    const auto it = peers_.find(peer);
    return it == peers_.end() ? first_ms_ : it->second.hold_ms;
  }

  size_t Size() const {
    std::lock_guard lock(mutex_);
    return peers_.size();
  }

private:
  struct Hold {
    int64_t asked_at = 0;
    int64_t hold_ms = 0;
  };

  const int64_t first_ms_;
  const int64_t top_ms_;
  const size_t max_peers_;
  mutable std::mutex mutex_;
  std::unordered_map<std::string, Hold> peers_;
};

} // namespace pp::mesh
