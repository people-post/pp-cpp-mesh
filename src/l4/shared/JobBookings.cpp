#include "mesh/shared/JobBookings.h"

#include <algorithm>
#include <utility>

namespace pp::mesh {

namespace {

constexpr pp::amp::AddressProof kNotProved = pp::amp::AddressProof::Unproven;

} // namespace

std::shared_ptr<JobBookings> JobBookings::Of(pp::amp::AmpRuntime& runtime) {
  static std::mutex mutex;
  static std::map<const pp::amp::AmpRuntime*, std::weak_ptr<JobBookings>> held;
  std::lock_guard lock(mutex);
  std::erase_if(held, [](const auto& entry) { return entry.second.expired(); });
  if (const auto it = held.find(&runtime); it != held.end()) {
    if (std::shared_ptr<JobBookings> kept = it->second.lock()) {
      return kept;
    }
  }
  auto made = std::make_shared<JobBookings>(runtime);
  held[&runtime] = made;
  return made;
}

JobBookings::JobBookings(pp::amp::AmpRuntime& runtime) : runtime_(runtime) {}

void JobBookings::Book(const std::string& peer_key, const std::vector<std::string>& multiaddrs,
                       std::optional<std::vector<std::string>> put_back) {
  std::lock_guard lock(mutex_);
  Key& key = keys_[peer_key];
  const bool alone = put_back.has_value();
  if (key.jobs++ == 0) {
    key = Key{.jobs = 1};
    if (put_back) {
      key.before = std::move(*put_back);
      key.replace = true;
    } else if (std::optional<std::string> first = runtime_.PreferredMultiaddr(peer_key)) {
      key.before.push_back(std::move(*first));
    }
  }
  if (alone) {
    if (runtime_.RegisterEndpoints(peer_key, multiaddrs, kNotProved)) {
      key.booked.insert(key.booked.end(), multiaddrs.begin(), multiaddrs.end());
    }
    return;
  }
  for (const std::string& ma : multiaddrs) {
    if (runtime_.RegisterEndpoint(peer_key, ma, kNotProved)) {
      key.booked.push_back(ma);
    }
  }
}

void JobBookings::End(const std::string& peer_key, const bool keep) {
  if (!runtime_.OnDriverThread()) {
    // Off the lane: the end is the lane's next turn of its own, as registrations posted through the ports are.
    runtime_.PostToIo([self = shared_from_this(), peer_key, keep] { self->End(peer_key, keep); });
    return;
  }
  std::lock_guard lock(mutex_);
  const auto it = keys_.find(peer_key);
  if (it == keys_.end()) {
    return;
  }
  it->second.kept = it->second.kept || keep;
  if (--it->second.jobs > 0) {
    return;
  }
  const Key key = std::move(it->second);
  keys_.erase(it);
  if (!key.kept) {
    PutBackLocked(peer_key, key);
  }
}

size_t JobBookings::JobsOn(const std::string& peer_key) const {
  std::lock_guard lock(mutex_);
  const auto it = keys_.find(peer_key);
  return it == keys_.end() ? 0 : it->second.jobs;
}

void JobBookings::PutBackLocked(const std::string& peer_key, const Key& key) {
  const std::optional<std::string> first = runtime_.PreferredMultiaddr(peer_key);
  if (!first || std::find(key.booked.begin(), key.booked.end(), *first) == key.booked.end()) {
    return; // none of the jobs' first now: registered by another, or forgotten already
  }
  if (key.before.empty()) {
    runtime_.UnregisterEndpoint(peer_key);
  } else if (key.replace) {
    (void)runtime_.RegisterEndpoints(peer_key, key.before, kNotProved);
  } else {
    (void)runtime_.RegisterEndpoint(peer_key, key.before.front(), kNotProved);
  }
}

} // namespace pp::mesh
