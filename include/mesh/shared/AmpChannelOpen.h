#pragma once

#include "amp/link/MeshRuntime.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

namespace pp::mesh {

/**
 * Convert a steady_clock wall deadline to an absolute Amp-clock deadline for
 * MeshRuntime::WhenChannelOpen. Never pass steady_clock::time_since_epoch() —
 * Amp uses MeshRuntime::NowMs() (often a virtual clock starting near 1e6).
 */
inline int64_t AmpDeadlineFromSteady(const pp::amp::MeshRuntime& runtime,
                                     const std::chrono::steady_clock::time_point deadline) {
  using Clock = std::chrono::steady_clock;
  const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
  const int64_t now = runtime.NowMs();
  return now + std::max<int64_t>(0, rem.count());
}

/** WhenChannelOpen with a steady_clock wall deadline (harness / product parks). */
inline void AmpWhenChannelOpen(pp::amp::MeshRuntime& runtime, const std::string& peer_key, const uint32_t channel_id,
                               const std::chrono::steady_clock::time_point deadline,
                               std::function<void(bool open)> done) {
  runtime.WhenChannelOpen(peer_key, channel_id, AmpDeadlineFromSteady(runtime, deadline), std::move(done));
}

/** AwaitChannelOpen with a steady_clock wall deadline: the open's id, or why not (resets one still opening then). */
inline void AmpAwaitChannelOpen(pp::amp::MeshRuntime& runtime, const std::string& peer_key, const uint32_t channel_id,
                                const std::chrono::steady_clock::time_point deadline, pp::amp::ChannelOpenCb done) {
  const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
  runtime.AwaitChannelOpen(peer_key, channel_id, std::max(rem, std::chrono::milliseconds(0)), std::move(done));
}

} // namespace pp::mesh
