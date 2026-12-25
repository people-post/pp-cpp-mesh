#include "mesh/l4/media_relay/MediaRelaySeatKeys.h"

#include <algorithm>

namespace pp::mesh {

MediaRelaySeatKeys::KeyResult MediaRelaySeatKeys::Key(const MediaRelayKeyId& next, const Clock::time_point now,
                                                      const std::chrono::milliseconds grace) {
  if (next == current_) {
    return KeyResult::Same;
  }
  if (std::find(moved_past_.begin(), moved_past_.end(), next) != moved_past_.end()) {
    return KeyResult::Past; // keys only go forward
  }
  grace_.emplace_back(current_, now + grace);
  if (grace_.size() > kMediaRelayLiveKeysPerSeat - 1) {
    grace_.erase(grace_.begin()); // the oldest live key goes first
  }
  moved_past_.push_back(current_);
  if (moved_past_.size() > kMediaRelayMovedPastKeysPerSeat) {
    moved_past_.pop_front();
  }
  current_ = next;
  return KeyResult::Moved;
}

bool MediaRelaySeatKeys::IsLive(const MediaRelayKeyId& id, const Clock::time_point now) const {
  if (id == current_) {
    return true;
  }
  return std::any_of(grace_.begin(), grace_.end(),
                     [&](const auto& entry) { return entry.first == id && now < entry.second; });
}

bool MediaRelaySeatKeys::Linked(const MediaRelaySeatKeys& a, const MediaRelaySeatKeys& b, const Clock::time_point now) {
  if (b.IsLive(a.current_, now)) {
    return true;
  }
  return std::any_of(a.grace_.begin(), a.grace_.end(),
                     [&](const auto& entry) { return now < entry.second && b.IsLive(entry.first, now); });
}

bool MediaRelaySeatKeys::Expire(const Clock::time_point now) {
  const size_t before = grace_.size();
  std::erase_if(grace_, [now](const auto& entry) { return entry.second <= now; });
  return grace_.size() != before;
}

std::optional<MediaRelaySeatKeys::Clock::time_point> MediaRelaySeatKeys::NextExpiry() const {
  std::optional<Clock::time_point> next;
  for (const auto& entry : grace_) {
    if (!next || entry.second < *next) {
      next = entry.second;
    }
  }
  return next;
}

} // namespace pp::mesh
