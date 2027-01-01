#include "mesh/shared/MinuteCounts.h"

#include <iterator>

namespace pp::mesh {

bool MinuteCounts::Allows(const std::string& key, const size_t limit, const Clock::time_point now) const {
  const auto it = windows_.find(key);
  return it == windows_.end() || Over(it->second, now) ? limit > 0 : it->second.count < limit;
}

void MinuteCounts::Note(const std::string& key, const Clock::time_point now) {
  if (windows_.size() > prune_past_) {
    for (auto it = windows_.begin(); it != windows_.end();) {
      it = Over(it->second, now) ? windows_.erase(it) : std::next(it);
    }
  }
  Window& window = windows_[key];
  if (window.count == 0 || Over(window, now)) {
    window = Window{now, 0};
  }
  ++window.count;
}

bool MinuteCounts::Take(const std::string& key, const size_t limit, const Clock::time_point now) {
  if (!Allows(key, limit, now)) {
    return false;
  }
  Note(key, now);
  return true;
}

} // namespace pp::mesh
