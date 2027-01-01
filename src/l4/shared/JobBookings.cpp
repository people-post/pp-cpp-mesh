#include "mesh/shared/JobBookings.h"

#include <algorithm>
#include <utility>

namespace pp::mesh {

namespace {

constexpr pp::amp::AddressProof kNotProved = pp::amp::AddressProof::Unproven;

bool Has(const std::vector<std::string>& list, const std::string& ma) {
  return std::find(list.begin(), list.end(), ma) != list.end();
}

} // namespace

JobBookings::Booking::~Booking() {
  if (!ended_.exchange(true)) {
    owner_->EndJob(peer_key_, /*keep=*/false, /*posted=*/true); // its holder went: wherever that runs, posted
  }
}

void JobBookings::Booking::End(const bool keep) {
  if (!ended_.exchange(true)) {
    owner_->EndJob(peer_key_, keep, /*posted=*/false);
  }
}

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

JobBookings::JobBookings(pp::amp::AmpRuntime& runtime) : runtime_(runtime), lane_(runtime.IoExecutor()) {}

std::shared_ptr<JobBookings::Booking> JobBookings::Book(const std::string& peer_key,
                                                        const std::vector<std::string>& multiaddrs,
                                                        std::optional<std::vector<std::string>> put_back) {
  if (lane_->RunsTasksOnCurrentThread()) {
    BookOnLane(peer_key, multiaddrs, std::move(put_back));
  } else {
    // The read of the book and the registrations, one lane turn: no registration posted through a port between them.
    lane_->RunAndWait([&] { BookOnLane(peer_key, multiaddrs, std::move(put_back)); });
  }
  return std::shared_ptr<Booking>(new Booking(shared_from_this(), peer_key));
}

void JobBookings::BookOnLane(const std::string& peer_key, const std::vector<std::string>& multiaddrs,
                             std::optional<std::vector<std::string>> put_back) {
  std::lock_guard lock(mutex_);
  Key& key = keys_[peer_key];
  const std::optional<std::string> first = runtime_.PreferredMultiaddr(peer_key);
  if (key.jobs++ == 0) {
    key = Key{.jobs = 1};
    if (first) {
      key.before.push_back(*first);
    }
  } else if (first && !Has(key.booked, *first)) {
    // Registered by another while a job ran: what is first now is what the key gets back first.
    std::erase(key.before, *first);
    if (!key.replace) {
      key.before.clear();
    }
    key.before.insert(key.before.begin(), *first);
  }
  const bool alone = put_back.has_value();
  if (put_back) {
    // The job's word for the key's candidates, after what the key gets back already.
    if (!key.replace) {
      key.replace = true;
      if (key.jobs == 1) {
        key.before.clear(); // the first job: its list is the key's candidates
      }
    }
    for (const std::string& ma : *put_back) {
      if (!Has(key.before, ma)) {
        key.before.push_back(ma);
      }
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

void JobBookings::EndJob(const std::string& peer_key, const bool keep, const bool posted) {
  if (!posted && lane_->RunsTasksOnCurrentThread()) {
    EndOnLane(peer_key, keep);
    return;
  }
  // Off the lane: the end is the lane's next turn of its own, as registrations posted through the ports are. After the
  // runtime went, the lane drops it.
  lane_->Post([self = shared_from_this(), peer_key, keep] { self->EndOnLane(peer_key, keep); });
}

void JobBookings::EndOnLane(const std::string& peer_key, const bool keep) {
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
  if (!first || !Has(key.booked, *first)) {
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
