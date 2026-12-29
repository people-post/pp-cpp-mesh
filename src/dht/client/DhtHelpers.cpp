#include "mesh/dht/client/DhtHelpers.h"

#include "crypto/Secret.h"

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace pp::mesh {

DhtHelpers::DhtHelpers(DhtClocks clocks) : clocks_(std::move(clocks)) {}

DhtHelperOrder DhtHelpers::Configure(const DhtHelperOrder order, const std::span<const uint8_t> secret) {
  std::lock_guard lock(mu_);
  if (order == DhtHelperOrder::InTurn) {
    order_ = DhtHelperOrder::InTurn;
    return order_;
  }
  if (!secret.empty()) {
    if (secret.size() < kHelperOrderSecretLeastBytes) {
      order_ = DhtHelperOrder::InTurn; // too short to keep the orders unguessable
      return order_;
    }
    keyed_.emplace(secret);
    drawn_ = false;
  } else if (!keyed_ || !drawn_) {
    const auto fresh = crypto::SecretArray<32>::Random(); // lasts while this object does
    keyed_.emplace(fresh.View());
    drawn_ = true;
  }
  order_ = DhtHelperOrder::ByTarget;
  return order_;
}

DhtHelperOrder DhtHelpers::Order() const {
  std::lock_guard lock(mu_);
  return order_;
}

std::vector<std::string> DhtHelpers::OrderFor(const std::string& target, const std::vector<std::string>& helpers) {
  std::vector<std::string> listed;
  std::unordered_set<std::string> seen;
  for (const std::string& helper : helpers) {
    if (!helper.empty() && seen.insert(helper).second) {
      listed.push_back(helper);
    }
  }
  if (listed.empty()) {
    return listed;
  }
  std::lock_guard lock(mu_);
  size_t start = 0;
  if (order_ == DhtHelperOrder::ByTarget && keyed_) {
    std::vector<std::pair<crypto::HmacSha256::Tag, std::string>> ranked;
    ranked.reserve(listed.size());
    for (std::string& helper : listed) {
      std::string message = target;
      message.push_back('\n'); // neither a PeerId nor a dial key holds a newline
      message += helper;
      ranked.emplace_back(
          keyed_->Mac(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(message.data()), message.size())),
          std::move(helper));
    }
    std::sort(ranked.begin(), ranked.end());
    for (size_t i = 0; i < ranked.size(); ++i) {
      listed[i] = std::move(ranked[i].second);
    }
    SweepLocked(clocks_.SteadyMs());
    if (const auto it = shifts_.find(target); it != shifts_.end()) {
      // Moved on within the target's first few helpers only: a target that is simply not there, missed again and
      // again, is learned by that many helpers, not by every one listed (docs/DHT.md § 8.4).
      start = it->second.by % std::min(listed.size(), kHelpersAskedPerLookup);
    }
  } else {
    start = turn_++ % listed.size();
  }
  std::rotate(listed.begin(), listed.begin() + static_cast<std::ptrdiff_t>(start), listed.end());
  return listed;
}

std::optional<size_t> DhtHelpers::NextToAsk(const std::vector<std::string>& order, size_t from, const size_t asked,
                                            const std::function<bool(const std::string&)>& skipped) {
  for (; from < order.size() && from < kHelpersLookedAtPerLookup && asked < kHelpersAskedPerLookup; ++from) {
    if (!skipped || !skipped(order[from])) {
      return from;
    }
  }
  return std::nullopt;
}

void DhtHelpers::NoteNotFound(const std::string& target) {
  std::lock_guard lock(mu_);
  if (order_ != DhtHelperOrder::ByTarget) {
    return;
  }
  const int64_t now_ms = clocks_.SteadyMs();
  SweepLocked(now_ms);
  auto it = shifts_.find(target);
  if (it == shifts_.end()) {
    if (shifts_.size() >= kHelperShiftTargets) {
      shifts_.erase(std::min_element(shifts_.begin(), shifts_.end(), [](const auto& a, const auto& b) {
        return a.second.until_ms < b.second.until_ms;
      }));
    }
    it = shifts_.emplace(target, Shift{}).first;
  }
  ++it->second.by;
  it->second.until_ms = now_ms + kHelperShiftMs;
}

size_t DhtHelpers::ShiftOf(const std::string& target) {
  std::lock_guard lock(mu_);
  SweepLocked(clocks_.SteadyMs());
  const auto it = shifts_.find(target);
  return it == shifts_.end() ? 0 : it->second.by;
}

int64_t DhtHelpers::RetryAfterMs(const std::optional<int64_t> given) {
  if (!given) {
    return kRetryAfterAbsentMs;
  }
  return std::clamp(*given, kRetryAfterLeastMs, kRetryAfterMostMs);
}

void DhtHelpers::Hold(const std::string& helper, const std::optional<int64_t> retry_after_ms) {
  std::lock_guard lock(mu_);
  const int64_t now_ms = clocks_.SteadyMs();
  SweepLocked(now_ms);
  held_until_ms_[helper] = now_ms + RetryAfterMs(retry_after_ms);
}

bool DhtHelpers::Held(const std::string& helper) {
  std::lock_guard lock(mu_);
  SweepLocked(clocks_.SteadyMs());
  return held_until_ms_.contains(helper);
}

size_t DhtHelpers::HeldCount() {
  std::lock_guard lock(mu_);
  SweepLocked(clocks_.SteadyMs());
  return held_until_ms_.size();
}

void DhtHelpers::SweepLocked(const int64_t now_ms) {
  std::erase_if(shifts_, [now_ms](const auto& entry) { return entry.second.until_ms <= now_ms; });
  std::erase_if(held_until_ms_, [now_ms](const auto& entry) { return entry.second <= now_ms; });
}

std::optional<std::string> DhtHelpedRound::Next(const std::function<bool(const std::string&)>& skipped) {
  const std::optional<size_t> at = DhtHelpers::NextToAsk(order_, at_, reached_.size(), skipped);
  if (!at) {
    asking_ = false;
    return std::nullopt;
  }
  at_ = *at;
  asking_ = true;
  asked_again_ = false;
  return order_[at_];
}

void DhtHelpedRound::Reached() {
  if (asking_) {
    reached_.insert(order_[at_]);
  }
}

bool DhtHelpedRound::AskAgain() {
  if (!asking_ || asked_again_) {
    return false;
  }
  asked_again_ = true;
  return true;
}

void DhtHelpedRound::PassOn() {
  if (asking_) {
    ++at_;
    asking_ = false;
  }
}

} // namespace pp::mesh
