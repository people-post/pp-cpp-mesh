#pragma once

#include "mesh/dht/DhtClocks.h"

#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>
#include <deque>

namespace pp::mesh {

/**
 * Per-peer sliding-window rate limit for DHT control ops. The window is steady time (the clock it is handed), in
 * seconds; counts completed Allow() grants.
 */
class DhtRateLimiter {
public:
  explicit DhtRateLimiter(int max_ops_per_window = 60, int window_seconds = 60, DhtClocks clocks = {});

  void Configure(int max_ops_per_window, int window_seconds);

  /** True when under limit; records the grant. Empty peer_key uses a shared bucket. */
  bool Allow(const std::string& peer_key);

  void Clear();

  /** Peers with an entry (tests: idle peers are dropped). */
  size_t TrackedPeers() const;

  /** Idle peers are dropped once per this many grants. */
  static constexpr size_t kSweepEveryGrants = 256;

private:
  void PruneLocked(std::deque<int64_t>& times, int64_t now_ms) const;

  DhtClocks clocks_;

  mutable std::mutex mutex_;
  int max_ops_per_window_ = 60;
  int window_seconds_ = 60;
  /** Each peer's grants in the window, steady ms. */
  std::unordered_map<std::string, std::deque<int64_t>> by_peer_;
  /** Grants since peers with no op left in the window were last dropped. */
  size_t grants_since_sweep_ = 0;
};

} // namespace pp::mesh
