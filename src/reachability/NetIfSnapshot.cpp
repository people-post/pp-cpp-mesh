#include "mesh/reachability/NetIfSnapshot.h"

#include <atomic>
#include <mutex>
#include <utility>

namespace pp::mesh::reachability_netif {
namespace {

using Clock = std::chrono::steady_clock;

struct State {
  // The reading and when it was listed.
  std::mutex reading_mu;
  std::shared_ptr<const NetIfLists> reading;
  Clock::time_point listed_at;
  std::function<NetIfLists()> list_for_test;
  // Who refreshes it: the hosts registered, the newest last. Held while a post is made, so dropping one waits it out.
  std::mutex hosts_mu;
  std::vector<std::pair<uint64_t, NetIfSnapshot::Post>> hosts;
  uint64_t next_id = 1;
  // When the listing under way was posted, in steady-clock ticks (0: none). One posted and never run (its worker went)
  // is given up after kGiveUpAfter. Atomic: a post may run the listing at once, under hosts_mu.
  std::atomic<Clock::rep> refresh_posted_at{0};
  // A network change came while a listing was under way: the one under way lists once more when it ends, as it may
  // have read the interfaces before the change.
  std::atomic<bool> list_again{false};
};

constexpr std::chrono::seconds kGiveUpAfter{30};

State& S() {
  static State* state = new State; // never destroyed: a worker may still list at exit
  return *state;
}

/** The listing, with no lock held: it may wait, and readers take reading_mu. */
NetIfLists ListNow() {
  std::function<NetIfLists()> list;
  {
    std::lock_guard lock(S().reading_mu);
    list = S().list_for_test;
  }
  if (list) {
    return list();
  }
  return NetIfLists{GlobalIpv6Addresses(), PublicIpv4Addresses(), LanIpv4Interfaces()};
}

void Keep(NetIfLists lists) {
  auto kept = std::make_shared<const NetIfLists>(std::move(lists));
  std::lock_guard lock(S().reading_mu);
  S().reading = std::move(kept);
  S().listed_at = Clock::now();
}

Clock::rep NowTicks() {
  return Clock::now().time_since_epoch().count();
}

/** The posted listing, on a host's worker: again while a change came during it, then marked done. */
void ListPosted() {
  for (;;) {
    S().list_again.store(false);
    Keep(ListNow());
    if (S().list_again.load()) {
      continue; // a change came while it listed
    }
    S().refresh_posted_at.store(0);
    if (!S().list_again.load()) {
      return;
    }
    // A change came as it was marked done. List once more, unless a listing posted since has the task: it lists
    // after this point and checks the mark itself.
    Clock::rep none = 0;
    if (!S().refresh_posted_at.compare_exchange_strong(none, NowTicks())) {
      return;
    }
  }
}

/**
 * A listing posted to the newest host; false when none is registered. One at a time: with one under way, a network
 * change (`after_change`) has it list once more when it ends.
 */
bool PostRefresh(const bool after_change) {
  std::lock_guard lock(S().hosts_mu);
  if (S().hosts.empty()) {
    return false;
  }
  const Clock::rep now = NowTicks();
  Clock::rep posted = S().refresh_posted_at.load();
  if (posted != 0 && Clock::duration(now - posted) < kGiveUpAfter) {
    if (!after_change) {
      return true; // one is under way
    }
    S().list_again.store(true);
    posted = S().refresh_posted_at.load();
    if (posted != 0) {
      return true; // under way: it sees the mark before it is done
    }
  }
  // None under way, or one given up. Taken with a compare: a listing ending now may take it back first, and then it
  // lists after this.
  if (!S().refresh_posted_at.compare_exchange_strong(posted, now)) {
    return true;
  }
  S().hosts.back().second([] { ListPosted(); });
  return true;
}

} // namespace

std::shared_ptr<const NetIfLists> NetIfSnapshot::Current() {
  std::shared_ptr<const NetIfLists> reading;
  bool stale = true;
  {
    std::lock_guard lock(S().reading_mu);
    reading = S().reading;
    stale = !reading || Clock::now() - S().listed_at >= kRefreshAfter;
  }
  if (!stale) {
    return reading;
  }
  if (reading && PostRefresh(/*after_change=*/false)) {
    return reading; // the last one, while a host's worker lists again
  }
  // Nothing listed yet (a host lists at Start, so: a caller with no host), or stale with no host to list it.
  Prime();
  std::lock_guard lock(S().reading_mu);
  return S().reading;
}

void NetIfSnapshot::Prime() {
  Keep(ListNow());
}

bool NetIfSnapshot::ListingUnderWay() {
  const Clock::rep posted = S().refresh_posted_at.load();
  return posted != 0 && Clock::duration(NowTicks() - posted) < kGiveUpAfter;
}

void NetIfSnapshot::RefreshSoon() {
  (void)PostRefresh(/*after_change=*/true);
}

NetIfSnapshot::Registration NetIfSnapshot::Register(Post post) {
  if (!post) {
    return Registration{};
  }
  std::lock_guard lock(S().hosts_mu);
  const uint64_t id = S().next_id++;
  S().hosts.emplace_back(id, std::move(post));
  return Registration{id};
}

NetIfSnapshot::Registration::~Registration() {
  if (id_ == 0) {
    return;
  }
  std::lock_guard lock(S().hosts_mu);
  std::erase_if(S().hosts, [this](const auto& host) { return host.first == id_; });
}

NetIfSnapshot::Registration& NetIfSnapshot::Registration::operator=(Registration&& other) noexcept {
  if (this != &other) {
    Registration gone(std::exchange(id_, std::exchange(other.id_, 0)));
  }
  return *this;
}

void NetIfSnapshot::ResetForTest(std::function<NetIfLists()> list) {
  S().refresh_posted_at.store(0);
  S().list_again.store(false);
  std::lock_guard lock(S().reading_mu);
  S().reading.reset();
  S().list_for_test = std::move(list);
}

void NetIfSnapshot::AgeForTest() {
  std::lock_guard lock(S().reading_mu);
  S().listed_at = Clock::time_point{};
}

} // namespace pp::mesh::reachability_netif
