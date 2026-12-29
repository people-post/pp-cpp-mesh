#include "mesh/reachability/NetIfSnapshot.h"
#include "mesh/reachability/Reachability.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

// Code on a lane reads the interface addresses from a snapshot; listing them, which can wait on the system, runs on a
// host's worker (NetIfSnapshot).
namespace pp::mesh::reachability_netif {
namespace {

using std::chrono::milliseconds;

NetIfLists ListsWith(const std::string& ip) {
  NetIfLists lists;
  lists.public_ipv4 = {ip};
  lists.lan_ipv4 = {LanIpv4If{ip, "eth0", true}};
  return lists;
}

class NetIfSnapshotTest : public ::testing::Test {
protected:
  /**
   * The listing: it reads `ip` as it starts, then takes `slow_ms` and waits while `hold` is set, as a listing that read
   * the interfaces and has not answered yet.
   */
  void SetUp() override {
    NetIfSnapshot::ResetForTest([this] {
      std::string ip;
      {
        std::lock_guard lock(mu_);
        ip = ip_;
      }
      listings_.fetch_add(1);
      const int slow = slow_ms_.load();
      if (slow > 0) {
        std::this_thread::sleep_for(milliseconds(slow));
      }
      while (hold_.load()) {
        std::this_thread::sleep_for(milliseconds(1));
      }
      return ListsWith(ip);
    });
  }
  void TearDown() override {
    registration_ = {};
    for (std::thread& worker : workers_) {
      worker.join();
    }
    NetIfSnapshot::ResetForTest();
  }

  void SetIp(const std::string& ip) {
    std::lock_guard lock(mu_);
    ip_ = ip;
  }
  /** A host's worker: each listing posted to it runs on a thread of its own. */
  void RegisterWorker() {
    registration_ = NetIfSnapshot::Register([this](std::function<void()> task) {
      posts_.fetch_add(1);
      workers_.emplace_back(std::move(task));
    });
  }
  void JoinWorkers() {
    for (std::thread& worker : workers_) {
      worker.join();
    }
    workers_.clear();
  }

  std::mutex mu_;
  std::string ip_ = "203.0.113.1";
  std::atomic<int> slow_ms_{0};
  std::atomic<bool> hold_{false};
  std::atomic<int> listings_{0};
  std::atomic<int> posts_{0};
  std::vector<std::thread> workers_;
  NetIfSnapshot::Registration registration_;
};

TEST_F(NetIfSnapshotTest, ASlowListingDoesNotHoldItsReader) {
  RegisterWorker();
  NetIfSnapshot::Prime(); // as a host's Start does
  ASSERT_EQ(listings_.load(), 1);
  SetIp("203.0.113.2");
  slow_ms_ = 500;
  NetIfSnapshot::AgeForTest();

  const auto began = std::chrono::steady_clock::now();
  const auto reading = NetIfSnapshot::Current();
  // A dial ranking and the addresses a host advertises, read where a lane reads them.
  (void)CollectAmpDialLocalContext();
  (void)EnumerateDialableLanIpv4Hosts();
  const auto took = std::chrono::steady_clock::now() - began;
  EXPECT_LT(took, milliseconds(250)) << "the reader waited on the listing";
  EXPECT_EQ(reading->public_ipv4, std::vector<std::string>{"203.0.113.1"}) << "the last reading, while it is listed";
  EXPECT_EQ(posts_.load(), 1) << "one listing posted, however many read meanwhile";

  JoinWorkers();
  EXPECT_EQ(NetIfSnapshot::Current()->public_ipv4, std::vector<std::string>{"203.0.113.2"});
  EXPECT_EQ(listings_.load(), 2);
}

TEST_F(NetIfSnapshotTest, AFreshReadingIsNotListedAgain) {
  RegisterWorker();
  NetIfSnapshot::Prime();
  for (int i = 0; i < 10; ++i) {
    (void)NetIfSnapshot::Current();
  }
  EXPECT_EQ(listings_.load(), 1);
  EXPECT_EQ(posts_.load(), 0);
}

TEST_F(NetIfSnapshotTest, ANetworkChangeListsAgainThoughTheReadingIsFresh) {
  RegisterWorker();
  NetIfSnapshot::Prime();
  SetIp("203.0.113.3");
  NetIfSnapshot::RefreshSoon();
  EXPECT_EQ(posts_.load(), 1);
  JoinWorkers();
  EXPECT_EQ(NetIfSnapshot::Current()->public_ipv4, std::vector<std::string>{"203.0.113.3"});
}

TEST_F(NetIfSnapshotTest, AChangeWhileAListingIsUnderWayListsOnceMore) {
  RegisterWorker();
  NetIfSnapshot::Prime();
  hold_ = true;
  NetIfSnapshot::RefreshSoon(); // a first change: listed on the worker, which reads the interfaces and is held
  while (listings_.load() < 2) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  SetIp("203.0.113.5");
  NetIfSnapshot::RefreshSoon(); // a second change, while the listing under way has the old addresses
  EXPECT_EQ(posts_.load(), 1) << "one listing at a time";
  EXPECT_TRUE(NetIfSnapshot::ListingUnderWay()) << "a reprobe waits for it";
  hold_ = false;
  JoinWorkers();
  EXPECT_EQ(NetIfSnapshot::Current()->public_ipv4, std::vector<std::string>{"203.0.113.5"})
      << "the change during the listing is listed, with no wait for the reading to go stale";
  EXPECT_EQ(listings_.load(), 3);
  EXPECT_EQ(posts_.load(), 1);
  EXPECT_FALSE(NetIfSnapshot::ListingUnderWay()) << "both listings ended";
}

TEST_F(NetIfSnapshotTest, WithNoHostAStaleReadingIsListedOnTheCaller) {
  EXPECT_EQ(NetIfSnapshot::Current()->public_ipv4, std::vector<std::string>{"203.0.113.1"}) << "none yet: listed";
  EXPECT_EQ(listings_.load(), 1);
  (void)NetIfSnapshot::Current();
  EXPECT_EQ(listings_.load(), 1) << "fresh";
  SetIp("203.0.113.4");
  NetIfSnapshot::AgeForTest();
  EXPECT_EQ(NetIfSnapshot::Current()->public_ipv4, std::vector<std::string>{"203.0.113.4"});
  EXPECT_EQ(listings_.load(), 2);
  NetIfSnapshot::RefreshSoon();
  EXPECT_EQ(listings_.load(), 2) << "a network change with no host: the next stale read lists";
}

TEST_F(NetIfSnapshotTest, AHostThatStoppedIsNotPostedTo) {
  RegisterWorker();
  NetIfSnapshot::Prime();
  registration_ = {};
  NetIfSnapshot::AgeForTest();
  (void)NetIfSnapshot::Current();
  EXPECT_EQ(posts_.load(), 0);
  EXPECT_EQ(listings_.load(), 2) << "listed on the caller, as with no host";
}

TEST_F(NetIfSnapshotTest, AListingUnderWayIsPostedOnce) {
  std::vector<std::function<void()>> dropped;
  registration_ = NetIfSnapshot::Register([&](std::function<void()> task) {
    posts_.fetch_add(1);
    dropped.push_back(std::move(task)); // a busy worker: not run yet
  });
  NetIfSnapshot::Prime();
  NetIfSnapshot::AgeForTest();
  (void)NetIfSnapshot::Current();
  (void)NetIfSnapshot::Current();
  EXPECT_EQ(posts_.load(), 1) << "under way";
  dropped.front()(); // it runs: the next stale reading is posted again
  NetIfSnapshot::AgeForTest();
  (void)NetIfSnapshot::Current();
  EXPECT_EQ(posts_.load(), 2);
  registration_ = {}; // before `dropped` goes
}

} // namespace
} // namespace pp::mesh::reachability_netif
