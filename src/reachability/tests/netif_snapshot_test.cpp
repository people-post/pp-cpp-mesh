#include "mesh/reachability/NetIfSnapshot.h"
#include "mesh/reachability/Reachability.h"
#include "mesh/reachability/ReachabilityNetIf.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <array>
#include <string>
#include <thread>
#include <vector>

// Code on a lane reads the interface addresses from a snapshot; listing them, which can wait on the system, runs on a
// host's worker (NetIfSnapshot).
namespace pp::mesh::reachability_netif {
namespace {

using std::chrono::milliseconds;

NetIfLists ListsWith(const std::string& ip, std::vector<std::string> networks = {}) {
  NetIfLists lists;
  lists.attached_networks = std::move(networks);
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
      std::vector<std::string> networks;
      {
        std::lock_guard lock(mu_);
        ip = ip_;
        networks = networks_;
      }
      listings_.fetch_add(1);
      const int slow = slow_ms_.load();
      if (slow > 0) {
        std::this_thread::sleep_for(milliseconds(slow));
      }
      while (hold_.load()) {
        std::this_thread::sleep_for(milliseconds(1));
      }
      return ListsWith(ip, networks);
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
  void SetNetworks(std::vector<std::string> networks) {
    std::lock_guard lock(mu_);
    networks_ = std::move(networks);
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
  std::vector<std::string> networks_;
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

// A host hears the attached networks of each listing that changed them, and no other: the first listing, then a change.
TEST_F(NetIfSnapshotTest, AChangeOfTheAttachedNetworksIsTold) {
  std::vector<std::vector<std::string>> told;
  registration_ = NetIfSnapshot::Register(
      [this](std::function<void()> task) {
        posts_.fetch_add(1);
        task(); // a worker that lists at once
      },
      [&told](const std::vector<std::string>& networks) { told.push_back(networks); });
  SetNetworks({"203.0.113.0/24"});
  NetIfSnapshot::Prime();
  ASSERT_EQ(told.size(), 1u) << "the first listing";
  EXPECT_EQ(told.back(), std::vector<std::string>{"203.0.113.0/24"});

  SetIp("203.0.113.9"); // a new address on the same network
  NetIfSnapshot::RefreshSoon();
  EXPECT_EQ(listings_.load(), 2);
  EXPECT_EQ(told.size(), 1u) << "the same networks: not told";

  SetNetworks({"198.51.100.0/24", "2001:db8::/64"});
  NetIfSnapshot::RefreshSoon();
  ASSERT_EQ(told.size(), 2u);
  EXPECT_EQ(told.back(), (std::vector<std::string>{"198.51.100.0/24", "2001:db8::/64"}));

  SetNetworks({});
  NetIfSnapshot::RefreshSoon();
  ASSERT_EQ(told.size(), 3u) << "none read: told too";
  EXPECT_TRUE(told.back().empty());

  registration_ = {};
  SetNetworks({"192.0.2.0/24"});
  NetIfSnapshot::Prime();
  EXPECT_EQ(told.size(), 3u) << "a dropped registration hears nothing";
}

TEST(AttachedNetworksTest, APrefixLengthIsTheMasksLeadingOnes) {
  const std::array<unsigned char, 4> v4_24{255, 255, 255, 0};
  const std::array<unsigned char, 4> v4_20{255, 255, 240, 0};
  const std::array<unsigned char, 4> v4_32{255, 255, 255, 255};
  const std::array<unsigned char, 4> v4_0{0, 0, 0, 0};
  EXPECT_EQ(PrefixLengthOfMask(v4_24.data(), v4_24.size()), 24);
  EXPECT_EQ(PrefixLengthOfMask(v4_20.data(), v4_20.size()), 20);
  EXPECT_EQ(PrefixLengthOfMask(v4_32.data(), v4_32.size()), 32);
  EXPECT_EQ(PrefixLengthOfMask(v4_0.data(), v4_0.size()), 0);
  std::array<unsigned char, 16> v6_64{};
  for (std::size_t i = 0; i < 8; ++i) {
    v6_64[i] = 0xff;
  }
  EXPECT_EQ(PrefixLengthOfMask(v6_64.data(), v6_64.size()), 64);
}

TEST(AttachedNetworksTest, AMaskWithAOneAfterAZeroHasNoPrefixLength) {
  const std::array<unsigned char, 4> gap_byte{255, 0, 255, 0};
  const std::array<unsigned char, 4> gap_bit{255, 255, 253, 0};
  const std::array<unsigned char, 4> late_bit{255, 255, 255, 1};
  EXPECT_EQ(PrefixLengthOfMask(gap_byte.data(), gap_byte.size()), -1);
  EXPECT_EQ(PrefixLengthOfMask(gap_bit.data(), gap_bit.size()), -1);
  EXPECT_EQ(PrefixLengthOfMask(late_bit.data(), late_bit.size()), -1);
}

TEST(AttachedNetworksTest, TheNetworksAddressKeepsThePrefixBitsOnly) {
  std::array<unsigned char, 4> addr{203, 0, 113, 77};
  KeepNetworkBits(addr.data(), addr.size(), 24);
  EXPECT_EQ(addr, (std::array<unsigned char, 4>{203, 0, 113, 0}));
  addr = {10, 1, 31, 5};
  KeepNetworkBits(addr.data(), addr.size(), 20);
  EXPECT_EQ(addr, (std::array<unsigned char, 4>{10, 1, 16, 0}));
  addr = {10, 1, 31, 5};
  KeepNetworkBits(addr.data(), addr.size(), 32);
  EXPECT_EQ(addr, (std::array<unsigned char, 4>{10, 1, 31, 5}));
  std::array<unsigned char, 16> v6{0x20, 0x01, 0x0d, 0xb8, 0, 1, 0, 2, 0xaa, 0xbb, 0, 0, 0, 0, 0, 9};
  KeepNetworkBits(v6.data(), v6.size(), 64);
  EXPECT_EQ(v6, (std::array<unsigned char, 16>{0x20, 0x01, 0x0d, 0xb8, 0, 1, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0}));
}

} // namespace
} // namespace pp::mesh::reachability_netif
