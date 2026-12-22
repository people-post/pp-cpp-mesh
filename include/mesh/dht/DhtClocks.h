#pragma once

#include <cstdint>
#include <functional>

namespace pp::mesh {

/**
 * The DHT's two times (pp-specs cpp-source-layout CS028), handed in by its owner. Wall time (UTC Unix ms) is for what is
 * stored and sent: a record's issue time, and whether a record has expired. Steady time (ms) is for how long: lookup
 * budgets, publish and refresh schedules, holds, cooldowns, the rate window. Either left empty is the system's (the
 * library's default, where an owner gives none).
 */
struct DhtClocks {
  std::function<int64_t()> wall_ms;
  std::function<int64_t()> steady_ms;

  int64_t WallMs() const;
  /** Wall time in whole seconds: a record's `issued_at` and lifetime are in seconds. */
  int64_t WallSeconds() const { return WallMs() / 1000; }
  int64_t SteadyMs() const;
};

} // namespace pp::mesh
