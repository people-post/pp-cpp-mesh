#include "mesh/dht/serve/DhtHelpLimiter.h"

#include <algorithm>
#include <cstdio>
#include <limits>

namespace pp::mesh {

namespace {

/** Every stranger whose network is not known shares this one (docs/DHT.md § 8.3): never no limit. */
const char* const kUnknownNetwork = "unknown";

DhtHelpLimits HeldWithin(DhtHelpLimits limits) {
  limits.in_flight = std::max<size_t>(limits.in_flight, 1);
  limits.per_minute = std::max<size_t>(limits.per_minute, 1);
  limits.strangers_in_flight = std::min(limits.strangers_in_flight, limits.in_flight);
  limits.strangers_per_minute = std::min(limits.strangers_per_minute, limits.per_minute);
  limits.network_in_flight = std::min(limits.network_in_flight, limits.strangers_in_flight);
  limits.asker_in_flight = std::min(std::max<size_t>(limits.asker_in_flight, 1), limits.in_flight);
  limits.asker_per_minute = std::min(std::max<size_t>(limits.asker_per_minute, 1), limits.per_minute);
  return limits;
}

} // namespace

DhtHelpLimiter::DhtHelpLimiter(DhtHelpLimits limits, DhtClocks clocks) : clocks_(std::move(clocks)) {
  Configure(limits);
}

void DhtHelpLimiter::Configure(DhtHelpLimits limits) {
  std::lock_guard lock(mutex_);
  limits_ = HeldWithin(limits);
}

DhtHelpLimits DhtHelpLimiter::Limits() const {
  std::lock_guard lock(mutex_);
  return limits_;
}

void DhtHelpLimiter::PruneLocked(std::deque<int64_t>& begun, const int64_t now_ms) {
  while (!begun.empty() && begun.front() <= now_ms - kMinuteMs) {
    begun.pop_front();
  }
}

int64_t DhtHelpLimiter::UntilWindowFrees(const std::deque<int64_t>& begun, const int64_t now_ms) {
  return begun.empty() ? 0 : begun.front() + kMinuteMs - now_ms;
}

template <typename Counts>
int64_t DhtHelpLimiter::UntilOneEndsLocked(const int64_t now_ms, Counts counts) const {
  int64_t soonest = std::numeric_limits<int64_t>::max();
  for (const auto& [slot, walk] : walks_) {
    if (counts(walk)) {
      soonest = std::min(soonest, walk.started_ms + kHelpWalkDeadlineMs - now_ms);
    }
  }
  return soonest == std::numeric_limits<int64_t>::max() ? 0 : soonest;
}

DhtHelpLimiter::Admission DhtHelpLimiter::Admit(const Ask& ask) {
  std::lock_guard lock(mutex_);
  const int64_t now = clocks_.SteadyMs();
  const bool stranger = ask.priority == DhtHelpPriority::Stranger;
  const std::string network = !stranger ? std::string() : ask.network.empty() ? kUnknownNetwork : ask.network;
  PruneLocked(begun_, now);
  PruneLocked(strangers_begun_, now);

  // Each limit that refuses adds how long until it has room; the answer is the latest of those, so the asker is
  // not told to come back while another limit would still refuse it.
  Admission out;
  bool refused = false;
  const auto refuse = [&](const Limit limit, const int64_t wait_ms) {
    if (!refused) {
      out.refused_by = limit;
      refused = true;
    }
    out.retry_after_ms = std::max(out.retry_after_ms, wait_ms);
  };
  const auto check = [&](const Limit limit, const size_t in_flight, const size_t max_in_flight,
                         const int64_t until_one_ends, const std::deque<int64_t>* begun, const size_t per_minute) {
    if (max_in_flight == 0 || (begun && per_minute == 0)) {
      refuse(limit, kClosedLimitRetryMs); // closed, not busy: nothing frees it
      return;
    }
    if (in_flight >= max_in_flight) {
      refuse(limit, until_one_ends);
    }
    if (begun && begun->size() >= per_minute) {
      refuse(limit, UntilWindowFrees(*begun, now));
    }
  };

  auto asker_it = askers_.find(ask.asker);
  if (asker_it != askers_.end()) {
    PruneLocked(asker_it->second.begun, now);
    check(Limit::Asker, asker_it->second.in_flight, limits_.asker_in_flight,
          UntilOneEndsLocked(now, [&](const Walk& w) { return w.asker == ask.asker; }), &asker_it->second.begun,
          limits_.asker_per_minute);
  }
  check(Limit::Helper, walks_.size(), limits_.in_flight, UntilOneEndsLocked(now, [](const Walk&) { return true; }),
        &begun_, limits_.per_minute);
  if (stranger) {
    check(Limit::Strangers, strangers_in_flight_, limits_.strangers_in_flight,
          UntilOneEndsLocked(now, [](const Walk& w) { return w.stranger; }), &strangers_begun_,
          limits_.strangers_per_minute);
    const auto net_it = networks_in_flight_.find(network);
    check(Limit::Network, net_it == networks_in_flight_.end() ? 0 : net_it->second, limits_.network_in_flight,
          UntilOneEndsLocked(now, [&](const Walk& w) { return w.stranger && w.network == network; }), nullptr, 0);
  }
  if (refused) {
    out.retry_after_ms = std::max<int64_t>(out.retry_after_ms, 1);
    return out;
  }

  out.admitted = true;
  out.slot = next_slot_++;
  walks_.emplace(out.slot, Walk{ask.asker, network, stranger, now});
  begun_.push_back(now);
  Asker& asker = askers_[ask.asker];
  ++asker.in_flight;
  asker.begun.push_back(now);
  if (stranger) {
    ++strangers_in_flight_;
    strangers_begun_.push_back(now);
    ++networks_in_flight_[network];
  }
  if (++admits_since_sweep_ >= 64) {
    admits_since_sweep_ = 0;
    SweepLocked(now);
  }
  return out;
}

void DhtHelpLimiter::Release(const uint64_t slot) {
  std::lock_guard lock(mutex_);
  const auto it = walks_.find(slot);
  if (it == walks_.end()) {
    return;
  }
  const Walk walk = std::move(it->second);
  walks_.erase(it);
  if (const auto asker = askers_.find(walk.asker); asker != askers_.end() && asker->second.in_flight > 0) {
    --asker->second.in_flight;
  }
  if (walk.stranger) {
    if (strangers_in_flight_ > 0) {
      --strangers_in_flight_;
    }
    if (const auto net = networks_in_flight_.find(walk.network); net != networks_in_flight_.end()) {
      if (--net->second == 0) {
        networks_in_flight_.erase(net);
      }
    }
  }
  SweepLocked(clocks_.SteadyMs());
}

void DhtHelpLimiter::SweepLocked(const int64_t now_ms) {
  // Askers with nothing in flight and nothing begun in the last minute keep no entry.
  for (auto it = askers_.begin(); it != askers_.end();) {
    PruneLocked(it->second.begun, now_ms);
    it = it->second.in_flight == 0 && it->second.begun.empty() ? askers_.erase(it) : std::next(it);
  }
}

void DhtHelpLimiter::Clear() {
  std::lock_guard lock(mutex_);
  walks_.clear();
  begun_.clear();
  strangers_begun_.clear();
  strangers_in_flight_ = 0;
  askers_.clear();
  networks_in_flight_.clear();
}

size_t DhtHelpLimiter::InFlight() const {
  std::lock_guard lock(mutex_);
  return walks_.size();
}

size_t DhtHelpLimiter::Tracked() const {
  std::lock_guard lock(mutex_);
  return askers_.size() + networks_in_flight_.size();
}

std::string NetworkOfLink(const pp::amp::LinkSnapshotEx& link) {
  const std::optional<pp::adp::IpEndpoint>& endpoint =
      link.path_kind == pp::amp::LinkPathKind::Carrier ? link.carrier_remote : link.remote;
  if (!endpoint) {
    return {};
  }
  const auto& a = endpoint->addr;
  char out[40];
  if (endpoint->family == pp::adp::IpEndpoint::Family::V4) {
    std::snprintf(out, sizeof(out), "ip4:%u.%u.%u", a[0], a[1], a[2]);
    return out;
  }
  // An IPv4 address carried in IPv6 (::ffff:a.b.c.d) is that IPv4 address's /24.
  const bool mapped =
      std::all_of(a.begin(), a.begin() + 10, [](uint8_t b) { return b == 0; }) && a[10] == 0xff && a[11] == 0xff;
  if (mapped) {
    std::snprintf(out, sizeof(out), "ip4:%u.%u.%u", a[12], a[13], a[14]);
    return out;
  }
  std::snprintf(out, sizeof(out), "ip6:%x:%x:%x", (a[0] << 8) | a[1], (a[2] << 8) | a[3], (a[4] << 8) | a[5]);
  return out;
}

} // namespace pp::mesh
