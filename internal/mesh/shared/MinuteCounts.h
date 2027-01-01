#pragma once

#include <chrono>
#include <cstddef>
#include <string>
#include <unordered_map>

namespace pp::mesh {

/**
 * How many times each key (a peer) did something this minute: a window per key that starts at its first count and
 * lasts a minute. Not locked: its owner's lock guards it.
 *
 * Past `prune_past` keys, a count first drops every key whose minute is over, so the map holds the keys of the last
 * minute (and at most `prune_past` more).
 */
class MinuteCounts {
public:
  using Clock = std::chrono::steady_clock;

  explicit MinuteCounts(size_t prune_past) : prune_past_(prune_past) {}

  /** Whether `key` has had fewer than `limit` this minute. */
  bool Allows(const std::string& key, size_t limit, Clock::time_point now) const;
  /** One more for `key` this minute. */
  void Note(const std::string& key, Clock::time_point now);
  /** One more for `key` this minute, or false (and nothing counted) when it had `limit`. */
  bool Take(const std::string& key, size_t limit, Clock::time_point now);
  /** `key`'s minute ends now. */
  void Forget(const std::string& key) { windows_.erase(key); }
  void SetPrunePast(size_t prune_past) { prune_past_ = prune_past; }

private:
  struct Window {
    Clock::time_point start{};
    size_t count = 0;
  };
  static bool Over(const Window& window, Clock::time_point now) {
    return now - window.start >= std::chrono::minutes(1);
  }

  std::unordered_map<std::string, Window> windows_;
  size_t prune_past_;
};

} // namespace pp::mesh
