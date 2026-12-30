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
  // Who hears a change of the attached networks. A mutex of its own: a listing may run inside a post, under hosts_mu.
  std::mutex listeners_mu;
  std::vector<std::pair<uint64_t, NetIfSnapshot::OnNetworks>> listeners;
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
  return NetIfLists{GlobalIpv6Addresses(), PublicIpv4Addresses(), LanIpv4Interfaces(), AttachedNetworks()};
}

void Keep(NetIfLists lists) {
  auto kept = std::make_shared<const NetIfLists>(std::move(lists));
  // Held from the swap through the calls: two listings that end together are told in the order they were kept.
  std::lock_guard listeners_lock(S().listeners_mu);
  bool changed = false;
  {
    std::lock_guard lock(S().reading_mu);
    changed = !S().reading || S().reading->attached_networks != kept->attached_networks;
    S().reading = kept;
    S().listed_at = Clock::now();
  }
  if (!changed) {
    return;
  }
  for (const auto& listener : S().listeners) {
    listener.second(kept->attached_networks);
  }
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

NetIfSnapshot::Registration NetIfSnapshot::Register(Post post, OnNetworks on_networks) {
  if (!post) {
    return Registration{};
  }
  uint64_t id = 0;
  {
    std::lock_guard lock(S().hosts_mu);
    id = S().next_id++;
    S().hosts.emplace_back(id, std::move(post));
  }
  if (on_networks) {
    std::lock_guard lock(S().listeners_mu);
    S().listeners.emplace_back(id, std::move(on_networks));
  }
  return Registration{id};
}

NetIfSnapshot::Registration::~Registration() {
  if (id_ == 0) {
    return;
  }
  {
    std::lock_guard lock(S().hosts_mu);
    std::erase_if(S().hosts, [this](const auto& host) { return host.first == id_; });
  }
  std::lock_guard lock(S().listeners_mu);
  std::erase_if(S().listeners, [this](const auto& listener) { return listener.first == id_; });
}

NetIfSnapshot::Registration& NetIfSnapshot::Registration::operator=(Registration&& other) noexcept {
  if (this != &other) {
    Registration gone(std::exchange(id_, std::exchange(other.id_, 0)));
  }
  return *this;
}

int PrefixLengthOfMask(const unsigned char* mask, const std::size_t bytes) {
  int length = 0;
  std::size_t i = 0;
  for (; i < bytes && mask[i] == 0xff; ++i) {
    length += 8;
  }
  if (i < bytes) {
    const unsigned char partial = mask[i];
    int ones = 0;
    while (ones < 8 && (partial & (0x80 >> ones)) != 0) {
      ++ones;
    }
    if (static_cast<unsigned char>(partial << ones) != 0) {
      return -1; // a one after a zero
    }
    length += ones;
    for (++i; i < bytes; ++i) {
      if (mask[i] != 0) {
        return -1;
      }
    }
  }
  return length;
}

void KeepNetworkBits(unsigned char* addr, const std::size_t bytes, const int prefix_len) {
  for (std::size_t i = 0; i < bytes; ++i) {
    const int bits_here = prefix_len - static_cast<int>(i * 8);
    if (bits_here >= 8) {
      continue;
    }
    addr[i] = bits_here <= 0 ? 0 : static_cast<unsigned char>(addr[i] & (0xff << (8 - bits_here)));
  }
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
