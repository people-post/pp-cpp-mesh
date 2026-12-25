#pragma once

#include "mesh/l4/media_relay/MediaRelaySeat.h"

#include <chrono>
#include <cstddef>
#include <deque>
#include <optional>
#include <utility>
#include <vector>

namespace pp::mesh {

/** How long a key a seat moved past stays live for it (MEDIA_FRAMES § Keys and links: `G`, part of the contract). */
inline constexpr std::chrono::milliseconds kMediaRelayKeyGrace{30000};
/** Keys live for one seat at most: its current key and the newest it moved past; the oldest goes first. */
inline constexpr size_t kMediaRelayLiveKeysPerSeat = 4;
/** The keys a seat moved past that it keeps, so none comes back: at least the last 64. */
inline constexpr size_t kMediaRelayMovedPastKeysPerSeat = 64;

/**
 * One seat's keys at a relay, by their ids (MEDIA_FRAMES § Keys and links): its current key, the keys it moved past
 * that are live for the grace after, and the ones it moved past. Two seats are linked while some key is live for
 * both. Every time is the caller's (a steady clock): no clock is read here.
 */
class MediaRelaySeatKeys {
public:
  using Clock = std::chrono::steady_clock;

  explicit MediaRelaySeatKeys(const MediaRelayKeyId& first) : current_(first) {}

  const MediaRelayKeyId& Current() const { return current_; }

  /** What a `key` did: the seat moved to the key, or it named the current key, or one the seat already moved past. */
  enum class KeyResult { Moved, Same, Past };

  /**
   * The seat's next key, from `now`: it becomes current, and the one before stays live until `now + grace`. Keys only
   * go forward: the current key or one moved past changes nothing.
   */
  KeyResult Key(const MediaRelayKeyId& next, Clock::time_point now,
                std::chrono::milliseconds grace = kMediaRelayKeyGrace);

  /** Whether `id` is live for this seat at `now`. */
  bool IsLive(const MediaRelayKeyId& id, Clock::time_point now) const;

  /** Whether some key is live for both seats at `now`. */
  static bool Linked(const MediaRelaySeatKeys& a, const MediaRelaySeatKeys& b, Clock::time_point now);

  /** Forget the moved-past keys whose grace ended by `now`; true when one did (links may have changed). */
  bool Expire(Clock::time_point now);

  /** When the next moved-past key stops being live; none when only the current one is. */
  std::optional<Clock::time_point> NextExpiry() const;

private:
  MediaRelayKeyId current_;
  /** Moved-past keys still live, oldest first, each with the end of its grace. */
  std::vector<std::pair<MediaRelayKeyId, Clock::time_point>> grace_;
  /** Every key it moved past, newest last: at most kMediaRelayMovedPastKeysPerSeat. */
  std::deque<MediaRelayKeyId> moved_past_;
};

} // namespace pp::mesh
