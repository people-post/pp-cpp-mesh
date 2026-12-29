// Keys, distance and the routing table of the DHT (docs/DHT.md § 4.1–4.2).
#include "mesh/dht/DhtKey.h"
#include "mesh/dht/DhtRoutingTable.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

std::string Hex(const DhtKey& key) {
  static const char* digits = "0123456789abcdef";
  std::string out;
  for (const uint8_t b : key) {
    out += digits[b >> 4];
    out += digits[b & 0xf];
  }
  return out;
}

/** A distinct base58 "PeerId" per index (any base58 text has a key). */
std::string Pid(int i) {
  static const std::string alphabet = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
  std::string tail;
  do {
    tail += alphabet[static_cast<size_t>(i % 58)];
    i /= 58;
  } while (i > 0);
  return "QmTest" + tail;
}

std::string Ma(int a, int b, int c, int d) {
  return "/ip4/" + std::to_string(a) + "." + std::to_string(b) + "." + std::to_string(c) + "." + std::to_string(d) +
         "/udp/1/adp/2";
}

// The contract's key: BLAKE2b-256 over the domain and the PeerId's multihash bytes.
TEST(DhtKeyTest, KeyOfAPeerIdMatchesTheContract) {
  // Independent: Python hashlib.blake2b(b"pp-mesh/dht/peer-routing/v1\0" + base58decode(id), digest_size=32).
  EXPECT_EQ(Hex(*DhtKeyOfPeerId("QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP")),
            "9fed9f77fb1dda22c3c37799476d29c4dc62ab175a8acec5319fd3ab07f3e867");
  EXPECT_EQ(Hex(*DhtKeyOfPeerId("QmeKYz9h9AozszFqAkRzwxx4xGheEMYRVrLHuh7EMG7Bie")),
            "47696f0f4fac9c5481b822db64e34e7b1c86964fd034be8e27c68f67a4f231b4");
  EXPECT_FALSE(DhtKeyOfPeerId("not base58: 0OIl"));
  EXPECT_FALSE(DhtKeyOfPeerId(""));
  EXPECT_EQ(*Base58Decode("111z"), (std::vector<uint8_t>{0, 0, 0, 0x39})) << "each leading 1 is a zero byte";
}

TEST(DhtKeyTest, BucketIndexAndCloseness) {
  DhtKey self{};
  DhtKey one{};
  one[31] = 1;
  DhtKey top{};
  top[0] = 0x80;
  EXPECT_EQ(DhtBucketIndex(self, self), -1);
  EXPECT_EQ(DhtBucketIndex(self, one), 0);
  EXPECT_EQ(DhtBucketIndex(self, top), 255);
  EXPECT_TRUE(DhtCloser(self, one, top));
  EXPECT_FALSE(DhtCloser(self, top, one));
  EXPECT_FALSE(DhtCloser(self, one, one));
}

/** Peers that fall in `self`'s bucket 255 (half of all keys do). */
std::vector<std::string> InTopBucket(const DhtRoutingTable& table, const size_t n) {
  std::vector<std::string> out;
  for (int i = 0; out.size() < n && i < 10000; ++i) {
    if (DhtBucketIndex(table.SelfKey(), *DhtKeyOfPeerId(Pid(i))) == 255) {
      out.push_back(Pid(i));
    }
  }
  return out;
}

TEST(DhtRoutingTableTest, AdmitsRefreshesAndRejectsItself) {
  DhtRoutingTable table("QmSeAfNode", 3);
  ASSERT_TRUE(table.Valid());
  EXPECT_EQ(table.NoteHeard("QmSeAfNode", Ma(1, 1, 1, 1), 0).heard, DhtRoutingTable::Heard::Rejected);
  EXPECT_EQ(table.NoteHeard("bad 0OIl", Ma(1, 1, 1, 1), 0).heard, DhtRoutingTable::Heard::Rejected);
  const auto peers = InTopBucket(table, 1);
  EXPECT_EQ(table.NoteHeard(peers[0], Ma(10, 0, 0, 1), 1).heard, DhtRoutingTable::Heard::Added);
  EXPECT_EQ(table.NoteHeard(peers[0], Ma(10, 0, 9, 1), 2).heard, DhtRoutingTable::Heard::Updated);
  EXPECT_EQ(table.Size(), 1u);
  EXPECT_EQ(table.Closest(table.SelfKey(), 1).front().multiaddr, Ma(10, 0, 9, 1));
}

// A full bucket keeps its long-lived entries: the newcomer waits, the oldest is to be pinged; when
// the oldest goes, the newest replacement moves in.
TEST(DhtRoutingTableTest, AFullBucketKeepsTheOldAndQueuesTheNew) {
  DhtRoutingTable table("QmSeAfNode", 3);
  const auto peers = InTopBucket(table, 5);
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(table.NoteHeard(peers[i], Ma(10, i, 0, 1), i).heard, DhtRoutingTable::Heard::Added);
  }
  const auto pending = table.NoteHeard(peers[3], Ma(10, 3, 0, 1), 10);
  EXPECT_EQ(pending.heard, DhtRoutingTable::Heard::Pending);
  ASSERT_TRUE(pending.ping.has_value());
  EXPECT_EQ(pending.ping->peer_id, peers[0]) << "the oldest heard";
  EXPECT_FALSE(table.Contains(peers[3]));
  table.Remove(peers[0]); // its ping went unanswered
  EXPECT_FALSE(table.Contains(peers[0]));
  EXPECT_TRUE(table.Contains(peers[3]));
  EXPECT_EQ(table.Size(), 3u);
}

// One subnet gets at most two places in a bucket — many keys behind one address cannot fill it.
TEST(DhtRoutingTableTest, ASubnetGetsAtMostTwoPlacesPerBucket) {
  DhtRoutingTable table("QmSeAfNode", 20);
  const auto peers = InTopBucket(table, 4);
  EXPECT_EQ(table.NoteHeard(peers[0], Ma(203, 0, 113, 1), 0).heard, DhtRoutingTable::Heard::Added);
  EXPECT_EQ(table.NoteHeard(peers[1], Ma(203, 0, 113, 2), 0).heard, DhtRoutingTable::Heard::Added);
  EXPECT_EQ(table.NoteHeard(peers[2], Ma(203, 0, 113, 3), 0).heard, DhtRoutingTable::Heard::Rejected);
  EXPECT_EQ(table.NoteHeard(peers[3], Ma(203, 0, 114, 3), 0).heard, DhtRoutingTable::Heard::Added);
}

TEST(DhtRoutingTableTest, ClosestIsSortedByDistance) {
  DhtRoutingTable table("QmSeAfNode", 20);
  for (int i = 0; i < 300; ++i) {
    (void)table.NoteHeard(Pid(i), Ma(10, i / 200, i % 200, 1), i);
  }
  const DhtKey target = *DhtKeyOfPeerId("QmSomeTarget");
  const auto closest = table.Closest(target, 8);
  ASSERT_EQ(closest.size(), 8u);
  for (size_t i = 1; i < closest.size(); ++i) {
    EXPECT_FALSE(DhtCloser(target, closest[i].key, closest[i - 1].key)) << "sorted, closest first";
  }
  // Nothing in the table is closer than the 8th.
  const auto all = table.Closest(target, 1000);
  EXPECT_EQ(all.front().peer_id, closest.front().peer_id);
  EXPECT_TRUE(table.StaleBuckets(0).empty()) << "nothing was heard before t=0";
  EXPECT_FALSE(table.StaleBuckets(1000).empty()) << "every bucket was last heard before t=1000";
}

TEST(DhtRoutingTableTest, ClosestLeavesOutTheAskerAndResetStartsOver) {
  DhtRoutingTable table;
  EXPECT_FALSE(table.Valid());
  EXPECT_EQ(table.NoteHeard(Pid(1), Ma(10, 0, 1, 1), 0).heard, DhtRoutingTable::Heard::Rejected) << "no self yet";
  table.Reset("QmSeAfNode");
  ASSERT_TRUE(table.Valid());
  for (int i = 0; i < 5; ++i) {
    (void)table.NoteHeard(Pid(i), Ma(10, 0, i, 1), i);
  }
  const DhtKey target = *DhtKeyOfPeerId(Pid(2));
  EXPECT_EQ(table.Closest(target, 1).front().peer_id, Pid(2));
  const auto without = table.Closest(target, 10, Pid(2));
  EXPECT_EQ(without.size(), 4u);
  EXPECT_TRUE(std::none_of(without.begin(), without.end(), [](const DhtContact& c) { return c.peer_id == Pid(2); }));
  ASSERT_TRUE(table.Find(Pid(3)).has_value());
  EXPECT_EQ(table.Find(Pid(3))->multiaddr, Ma(10, 0, 3, 1));

  table.Reset("QmSeAfNode");
  EXPECT_EQ(table.Size(), 5u) << "the same self: kept";
  table.Reset("QmAnotherSeAf");
  EXPECT_TRUE(table.Valid());
  EXPECT_EQ(table.Size(), 0u) << "another self: start over";
  table.Reset("QmAnotherSeAf", 4);
  EXPECT_EQ(table.K(), 4u);
  const auto peers = InTopBucket(table, 6);
  for (size_t i = 0; i < peers.size(); ++i) {
    (void)table.NoteHeard(peers[i], Ma(10, 1, static_cast<int>(i), 1), 0);
  }
  EXPECT_EQ(table.InBucket(255).size(), 4u) << "buckets of k = 4";
}

// --- Candidates (docs/DHT.md § 4.2a) ---

/** `n` peers in bucket `index` of `self`, skipping the first `skip` of them. */
std::vector<std::string> PeersInBucket(const DhtRoutingTable& table, const int index, const size_t n,
                                       const size_t skip = 0) {
  std::vector<std::string> out;
  size_t seen = 0;
  for (int i = 0; out.size() < n && i < 200000; ++i) {
    if (DhtBucketIndex(table.SelfKey(), *DhtKeyOfPeerId(Pid(i))) == index && seen++ >= skip) {
      out.push_back(Pid(i));
    }
  }
  return out;
}

std::string Hinter(int i) {
  return Pid(1'000'000 + i);
}

using Noted = DhtRoutingTable::Noted;

TEST(DhtRoutingTableTest, ACandidateIsNeverOurselvesAnEntryAReplacementOrOneAlready) {
  DhtRoutingTable table("QmSeAfNode", 2);
  const auto peers = InTopBucket(table, 5);
  EXPECT_EQ(table.NoteCandidate("QmSeAfNode", Ma(10, 0, 0, 1), Hinter(0), 0), Noted::Refused);
  EXPECT_EQ(table.NoteCandidate("bad 0OIl", Ma(10, 0, 0, 1), Hinter(0), 0), Noted::Refused);
  EXPECT_EQ(table.NoteCandidate(peers[4], "", Hinter(0), 0), Noted::Refused) << "no address";
  EXPECT_EQ(table.NoteCandidate(peers[4], Ma(10, 0, 0, 1), "", 0), Noted::Refused) << "no hinting server";
  ASSERT_EQ(table.NoteHeard(peers[0], Ma(10, 1, 0, 1), 0).heard, DhtRoutingTable::Heard::Added);
  ASSERT_EQ(table.NoteHeard(peers[1], Ma(10, 2, 0, 1), 0).heard, DhtRoutingTable::Heard::Added);
  ASSERT_EQ(table.NoteHeard(peers[2], Ma(10, 3, 0, 1), 0).heard, DhtRoutingTable::Heard::Pending);
  EXPECT_EQ(table.NoteCandidate(peers[0], Ma(10, 9, 0, 1), Hinter(0), 0), Noted::Refused) << "an entry";
  EXPECT_EQ(table.Find(peers[0])->multiaddr, Ma(10, 1, 0, 1)) << "a hint never moves an entry's address";
  EXPECT_EQ(table.NoteCandidate(peers[2], Ma(10, 9, 0, 1), Hinter(0), 0), Noted::Refused) << "a replacement";
  EXPECT_EQ(table.NoteCandidate(peers[3], Ma(10, 4, 0, 1), Hinter(0), 0), Noted::Added);
  EXPECT_EQ(table.NoteCandidate(peers[3], Ma(10, 5, 0, 1), Hinter(1), 0), Noted::Refused) << "one already";
  const auto listed = table.CandidatesInBucket(255, 0);
  ASSERT_EQ(listed.size(), 1u);
  EXPECT_EQ(listed[0].multiaddr, Ma(10, 4, 0, 1)) << "a later hint never moves a candidate's address";
  EXPECT_EQ(listed[0].hinted_by, Hinter(0));
  EXPECT_EQ(table.CandidateCount(), 1u);
  EXPECT_FALSE(table.Contains(peers[3])) << "a candidate is no entry";
  EXPECT_TRUE(table.Closest(*DhtKeyOfPeerId(peers[3]), 10).size() == 2u) << "nobody is told of a candidate";
}

// Condition: not steerable by the newest hint. One candidate a bucket from each server, across walks.
TEST(DhtRoutingTableTest, OneCandidateABucketFromEachServerAcrossWalks) {
  DhtRoutingTable table("QmSeAfNode");
  const auto top = InTopBucket(table, 3);
  const auto next = PeersInBucket(table, 254, 1);
  EXPECT_EQ(table.NoteCandidate(top[0], Ma(10, 0, 0, 1), Hinter(0), 0), Noted::Added);
  EXPECT_EQ(table.NoteCandidate(top[1], Ma(10, 1, 0, 1), Hinter(0), 5), Noted::Refused) << "a later walk, same server";
  EXPECT_EQ(table.NoteCandidate(next[0], Ma(10, 2, 0, 1), Hinter(0), 5), Noted::Added) << "another bucket";
  EXPECT_EQ(table.NoteCandidate(top[1], Ma(10, 1, 0, 1), Hinter(1), 5), Noted::Added) << "another server";
  table.CandidatePinged(top[0]);
  EXPECT_EQ(table.NoteCandidate(top[2], Ma(10, 3, 0, 1), Hinter(0), 6), Noted::Added) << "its place is free again";
}

TEST(DhtRoutingTableTest, ASubnetGetsAtMostTwoCandidatesABucket) {
  DhtRoutingTable table("QmSeAfNode");
  const auto peers = InTopBucket(table, 4);
  EXPECT_EQ(table.NoteCandidate(peers[0], Ma(203, 0, 113, 1), Hinter(0), 0), Noted::Added);
  EXPECT_EQ(table.NoteCandidate(peers[1], Ma(203, 0, 113, 2), Hinter(1), 0), Noted::Added);
  EXPECT_EQ(table.NoteCandidate(peers[2], Ma(203, 0, 113, 3), Hinter(2), 0), Noted::Refused);
  EXPECT_EQ(table.NoteCandidate(peers[3], Ma(203, 0, 114, 3), Hinter(3), 0), Noted::Added);
}

// Condition: a full list refuses newcomers until one goes; one goes at kCandidateAgeMs, not before.
TEST(DhtRoutingTableTest, AFullCandidateListRefusesNewcomersUntilOneAgesOut) {
  DhtRoutingTable table("QmSeAfNode");
  const auto peers = InTopBucket(table, DhtRoutingTable::kCandidates + 1);
  for (size_t i = 0; i < DhtRoutingTable::kCandidates; ++i) {
    const int n = static_cast<int>(i);
    EXPECT_EQ(table.NoteCandidate(peers[i], Ma(10, n, 0, 1), Hinter(n), n == 0 ? 0 : 1000), Noted::Added);
  }
  const std::string& late = peers.back();
  EXPECT_EQ(table.NoteCandidate(late, Ma(10, 99, 0, 1), Hinter(99), 0), Noted::Refused) << "full";
  EXPECT_EQ(table.NoteCandidate(late, Ma(10, 99, 0, 1), Hinter(99), DhtRoutingTable::kCandidateAgeMs - 1),
            Noted::Refused)
      << "the oldest not aged yet";
  EXPECT_EQ(table.NoteCandidate(late, Ma(10, 99, 0, 1), Hinter(99), DhtRoutingTable::kCandidateAgeMs), Noted::Added)
      << "the oldest aged out";
  const auto listed = table.CandidatesInBucket(255, DhtRoutingTable::kCandidateAgeMs);
  EXPECT_EQ(listed.size(), DhtRoutingTable::kCandidates);
  EXPECT_TRUE(std::none_of(listed.begin(), listed.end(), [&](const DhtCandidate& c) { return c.peer_id == peers[0]; }));
  EXPECT_EQ(table.CandidatesInBucket(255, 1000 + DhtRoutingTable::kCandidateAgeMs).size(), 1u);
}

// Condition: one ping in flight a bucket, only buckets with room, and the minute's cap however many lists are full.
TEST(DhtRoutingTableTest, CandidatePingsGoOneABucketToBucketsWithRoomAtMostFourAMinute) {
  DhtRoutingTable table("QmSeAfNode", 2);
  // Seven buckets, each list full (8 servers, 8 subnets).
  std::vector<std::vector<std::string>> lists;
  for (int index = 255; index >= 249; --index) {
    lists.push_back(PeersInBucket(table, index, DhtRoutingTable::kCandidates));
    ASSERT_EQ(lists.back().size(), DhtRoutingTable::kCandidates);
    for (size_t i = 0; i < DhtRoutingTable::kCandidates; ++i) {
      ASSERT_EQ(
          table.NoteCandidate(lists.back()[i], Ma(10, index, static_cast<int>(i), 1), Hinter(static_cast<int>(i)), 0),
          Noted::Added);
    }
  }
  // Bucket 255 is full of entries: no room, no ping for its candidates.
  const auto entries = PeersInBucket(table, 255, 2, DhtRoutingTable::kCandidates);
  ASSERT_EQ(table.NoteHeard(entries[0], Ma(172, 16, 0, 1), 0).heard, DhtRoutingTable::Heard::Added);
  ASSERT_EQ(table.NoteHeard(entries[1], Ma(172, 16, 1, 1), 0).heard, DhtRoutingTable::Heard::Added);

  std::vector<DhtCandidate> taken;
  for (uint64_t r = 0; r < 100; ++r) {
    if (auto c = table.TakeCandidateToPing(0, r * 7919)) {
      taken.push_back(*c);
    }
  }
  ASSERT_EQ(taken.size(), DhtRoutingTable::kCandidatePingsPerMinute) << "the minute's cap";
  std::vector<int> buckets;
  for (const DhtCandidate& c : taken) {
    EXPECT_TRUE(c.pinging);
    buckets.push_back(DhtBucketIndex(table.SelfKey(), *DhtKeyOfPeerId(c.peer_id)));
  }
  std::sort(buckets.begin(), buckets.end());
  EXPECT_EQ(std::adjacent_find(buckets.begin(), buckets.end()), buckets.end()) << "one a bucket";
  EXPECT_EQ(std::count(buckets.begin(), buckets.end(), 255), 0) << "a full bucket has no room";

  for (const DhtCandidate& c : taken) {
    table.CandidatePinged(c.peer_id);
  }
  EXPECT_EQ(table.CandidateCount(), 7 * DhtRoutingTable::kCandidates - 4) << "each pinged one goes";
  EXPECT_FALSE(table.TakeCandidateToPing(59'999, 1).has_value()) << "still the same minute";
  size_t next_minute = 0;
  for (uint64_t r = 0; r < 100; ++r) {
    next_minute += table.TakeCandidateToPing(60'000, r).has_value() ? 1 : 0;
  }
  EXPECT_EQ(next_minute, DhtRoutingTable::kCandidatePingsPerMinute) << "the next minute's";
}

TEST(DhtRoutingTableTest, OnePingInFlightABucketUntilItEnds) {
  DhtRoutingTable table("QmSeAfNode");
  const auto peers = InTopBucket(table, 2);
  ASSERT_EQ(table.NoteCandidate(peers[0], Ma(10, 0, 0, 1), Hinter(0), 0), Noted::Added);
  ASSERT_EQ(table.NoteCandidate(peers[1], Ma(10, 1, 0, 1), Hinter(1), 0), Noted::Added);
  const auto first = table.TakeCandidateToPing(0, 0);
  ASSERT_TRUE(first.has_value());
  EXPECT_FALSE(table.TakeCandidateToPing(0, 1).has_value()) << "its bucket's ping is in flight";
  EXPECT_EQ(table.CandidatesInBucket(255, DhtRoutingTable::kCandidateAgeMs).size(), 1u)
      << "the one in flight does not age out";
  table.CandidatePinged(first->peer_id);
  constexpr int64_t kLater = DhtRoutingTable::kCandidateAgeMs;
  EXPECT_FALSE(table.TakeCandidateToPing(kLater, 0).has_value()) << "the other aged out meanwhile";
  ASSERT_EQ(table.NoteCandidate(peers[1], Ma(10, 1, 0, 1), Hinter(1), kLater + 10), Noted::Added) << "named anew";
  const auto second = table.TakeCandidateToPing(kLater + 11, 0);
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second->peer_id, peers[1]);
}

// Condition: the one to ping is picked at random, among the buckets and then among a bucket's candidates.
TEST(DhtRoutingTableTest, TheCandidateToPingIsPickedAtRandom) {
  std::set<std::string> picked;
  std::set<int> picked_buckets;
  for (uint64_t r = 0; r < 64; ++r) {
    DhtRoutingTable table("QmSeAfNode");
    for (const int index : {255, 254}) {
      const auto peers = PeersInBucket(table, index, DhtRoutingTable::kCandidates);
      for (size_t i = 0; i < peers.size(); ++i) {
        (void)table.NoteCandidate(peers[i], Ma(10, index, static_cast<int>(i), 1), Hinter(static_cast<int>(i)), 0);
      }
    }
    const auto c = table.TakeCandidateToPing(0, r);
    ASSERT_TRUE(c.has_value());
    picked.insert(c->peer_id);
    picked_buckets.insert(DhtBucketIndex(table.SelfKey(), *DhtKeyOfPeerId(c->peer_id)));
  }
  EXPECT_EQ(picked_buckets.size(), 2u);
  EXPECT_EQ(picked.size(), 2 * DhtRoutingTable::kCandidates) << "every candidate can be the one, not the newest";
}

TEST(DhtRoutingTableTest, EmptyBucketsWithCandidatesNameOneOfThem) {
  DhtRoutingTable table("QmSeAfNode");
  const auto top = InTopBucket(table, 2);
  const auto next = PeersInBucket(table, 254, 2);
  ASSERT_EQ(table.NoteCandidate(top[0], Ma(10, 0, 0, 1), Hinter(0), 0), Noted::Added);
  ASSERT_EQ(table.NoteCandidate(next[0], Ma(10, 1, 0, 1), Hinter(0), 0), Noted::Added);
  ASSERT_EQ(table.NoteHeard(next[1], Ma(10, 2, 0, 1), 0).heard, DhtRoutingTable::Heard::Added);
  const auto empty = table.EmptyBucketsWithCandidates(0, 3);
  ASSERT_EQ(empty.size(), 1u) << "bucket 254 holds an entry";
  EXPECT_EQ(empty[0].first, 255);
  EXPECT_EQ(empty[0].second, top[0]);
  EXPECT_TRUE(table.EmptyBucketsWithCandidates(DhtRoutingTable::kCandidateAgeMs, 3).empty()) << "aged out";
}

TEST(DhtRoutingTableTest, HeardFromItselfACandidateIsNoLongerOne) {
  DhtRoutingTable table("QmSeAfNode");
  const auto peers = InTopBucket(table, 1);
  ASSERT_EQ(table.NoteCandidate(peers[0], Ma(10, 0, 0, 1), Hinter(0), 0), Noted::Added);
  ASSERT_TRUE(table.TakeCandidateToPing(0, 0).has_value());
  EXPECT_EQ(table.NoteHeard(peers[0], Ma(10, 0, 0, 1), 1).heard, DhtRoutingTable::Heard::Added);
  EXPECT_EQ(table.CandidateCount(), 0u);
  table.CandidatePinged(peers[0]); // its ping's end comes after: no harm
  EXPECT_TRUE(table.Contains(peers[0]));
}

TEST(DhtRoutingTableTest, ResetDropsTheCandidatesAndThePace) {
  DhtRoutingTable table("QmSeAfNode");
  auto peers = InTopBucket(table, DhtRoutingTable::kCandidates);
  for (size_t i = 0; i < peers.size(); ++i) {
    (void)table.NoteCandidate(peers[i], Ma(10, static_cast<int>(i), 0, 1), Hinter(static_cast<int>(i)), 0);
  }
  for (int i = 0; i < 4; ++i) {
    if (auto c = table.TakeCandidateToPing(0, 0)) {
      table.CandidatePinged(c->peer_id);
    }
  }
  ASSERT_FALSE(table.TakeCandidateToPing(1, 0).has_value()) << "the minute's cap";
  table.Reset("QmAnotherSeAf");
  EXPECT_EQ(table.CandidateCount(), 0u) << "another self: start over";
  peers = InTopBucket(table, 1);
  ASSERT_EQ(table.NoteCandidate(peers[0], Ma(10, 0, 0, 1), Hinter(0), 2), Noted::Added);
  EXPECT_TRUE(table.TakeCandidateToPing(2, 0).has_value()) << "a new minute";
}

// Condition (proof): every hinting server is one party's, answering every walk with its own peers. Its share of a
// bucket stays what it is today: one candidate a bucket from each of its servers, its subnet's 2, and once admitted no
// more than kMaxPerSubnet entries; another server's hint still finds a place.
TEST(DhtRoutingTableTest, OnePartysHintsGainNoMoreOfABucketThanToday) {
  DhtRoutingTable table("QmSeAfNode");
  const auto party = InTopBucket(table, 200);
  int walk_time = 0;
  for (int walk = 0; walk < 50; ++walk) {
    for (int server = 0; server < 20; ++server) {
      for (int hint = 0; hint < 20; ++hint) {
        const size_t i = static_cast<size_t>((walk * 7 + server * 3 + hint) % 200);
        (void)table.NoteCandidate(party[i], Ma(198, 51, 100, static_cast<int>(i % 250) + 1), Hinter(500 + server),
                                  walk_time++);
      }
    }
  }
  auto listed = table.CandidatesInBucket(255, walk_time);
  EXPECT_EQ(listed.size(), DhtRoutingTable::kMaxPerSubnet) << "the party's one /24";
  const auto honest = PeersInBucket(table, 255, 1, 200);
  EXPECT_EQ(table.NoteCandidate(honest[0], Ma(192, 0, 2, 1), Hinter(0), walk_time), Noted::Added);

  // Every one it named answers as a participant: the bucket holds no more of its subnet than any entries could.
  for (size_t i = 0; i < party.size(); ++i) {
    (void)table.NoteHeard(party[i], Ma(198, 51, 100, static_cast<int>(i % 250) + 1), walk_time);
  }
  EXPECT_EQ(table.InBucket(255).size(), DhtRoutingTable::kMaxPerSubnet);

  // Spread over many subnets, its servers hold one candidate each: three servers, three places, whatever they name.
  DhtRoutingTable spread("QmSeAfNode");
  const auto named = InTopBucket(spread, 60);
  for (int walk = 0; walk < 20; ++walk) {
    for (int server = 0; server < 3; ++server) {
      const size_t i = static_cast<size_t>(walk * 3 + server);
      (void)spread.NoteCandidate(named[i], Ma(100, 64, static_cast<int>(i), 1), Hinter(500 + server), walk);
    }
  }
  EXPECT_EQ(spread.CandidatesInBucket(255, 20).size(), 3u);
  EXPECT_EQ(spread.NoteCandidate(honest[0], Ma(192, 0, 2, 1), Hinter(0), 20), Noted::Added);
}

} // namespace
} // namespace pp::mesh
