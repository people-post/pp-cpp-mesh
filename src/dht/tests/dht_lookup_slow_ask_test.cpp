// A lookup on a test clock (docs/DHT.md § 4.4): a slow ask gives up its place, and near peers that gave no answer
// draw one more slice of the asker's own table.
#include "mesh/dht/client/DhtLookup.h"
#include "mesh/dht/client/DhtTableSeeds.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <unordered_set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace pp::mesh {
namespace {

std::string Pid(int i) {
  static const std::string alphabet = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
  std::string id = "QmWay"; // base58: every id a PeerId has a key
  do {
    id += alphabet[static_cast<size_t>(i % 58)];
    i /= 58;
  } while (i > 0);
  return id;
}

std::string Ma(const std::string& peer_id, const int net) {
  std::string ma = "/ip4/10.7." + std::to_string(net) + ".1/udp/1/adp/2/p2p/";
  ma += peer_id;
  return ma;
}

constexpr int64_t kNever = 1'000'000; // answers long after any budget

/** A network of scripted peers on a test clock, with the timers a lookup sets. */
struct World {
  struct Peer {
    int64_t delay_ms = 100;
    /** Fails (no answer) after `delay_ms` instead of answering. */
    bool fails = false;
    std::optional<int64_t> record_seq;
    std::vector<DhtCloserPeer> names;
    /** Its record gives the asker no way to the target (its owner's judgement). */
    bool no_way_here = false;
    /** Set: it answers only when asked at this address (elsewhere, nobody does). */
    std::string only_at;
    /** It answers as the target itself (a self answer). */
    bool self = false;
  };

  int64_t now = 0;
  std::multimap<int64_t, std::function<void()>> timers;
  std::map<std::string, Peer> peers;
  std::string target;
  std::vector<std::pair<int64_t, std::string>> asks;         // when, whom
  std::vector<std::pair<std::string, std::string>> asked_at; // whom, at which address (empty: its dial key's own)
  size_t inflight = 0;
  size_t max_inflight = 0;
  size_t done_calls = 0;
  int64_t done_at = -1;
  std::optional<DhtLookup::Outcome> outcome;

  void After(const int64_t ms, std::function<void()> fn) { timers.emplace(now + ms, std::move(fn)); }

  /** Runs every timer due up to `until`, in order. */
  void RunUntil(const int64_t until) {
    while (!timers.empty() && timers.begin()->first <= until) {
      auto it = timers.begin();
      now = std::max(now, it->first);
      std::function<void()> fn = std::move(it->second);
      timers.erase(it);
      fn();
    }
    now = std::max(now, until);
  }

  DhtLookup::Limits Limits(const size_t k, const size_t alpha) {
    DhtLookup::Limits limits = DhtLookup::Limits::ForK(k);
    limits.alpha = alpha;
    limits.clocks.steady_ms = [this] { return now; };
    limits.post_after = [this](const std::chrono::milliseconds delay, std::function<void()> wake) {
      After(delay.count(), std::move(wake));
    };
    return limits;
  }

  void Ask(const DhtLookupCandidate& asked, const DhtLookup::AnswerCb& answer) {
    asks.emplace_back(now, asked.peer_key);
    asked_at.emplace_back(asked.peer_key, asked.hint_addr);
    ++inflight;
    max_inflight = std::max(max_inflight, inflight);
    const auto it = peers.find(asked.peer_key);
    Peer peer = it == peers.end() ? Peer{kNever, true, std::nullopt, {}} : it->second;
    peer.fails = peer.fails || (!peer.only_at.empty() && asked.hint_addr != peer.only_at);
    After(peer.delay_ms, [this, peer, answer] {
      --inflight;
      if (peer.fails) {
        answer(std::nullopt);
        return;
      }
      DhtLookupAnswer out;
      if (peer.record_seq) {
        out.record = PeerRoutingRecord{};
        out.record->peer_id = target;
        out.record->seq = *peer.record_seq;
        out.no_way_here = peer.no_way_here;
        out.self_answer = peer.self;
      }
      out.closer = peer.names;
      answer(std::move(out));
    });
  }

  void Run(std::vector<DhtLookupCandidate> seeds, const DhtLookup::Limits& limits, DhtLookupReserve reserve = {},
           DhtLookup::SkipAt skip = {}) {
    DhtLookup::RunSkippingAt(
        target, std::move(seeds), limits,
        [this](const DhtLookupCandidate& c, const DhtLookup::AnswerCb& answer) { Ask(c, answer); }, std::move(skip),
        [this](DhtLookup::Outcome o) {
          ++done_calls;
          done_at = now;
          outcome = std::move(o);
        },
        std::move(reserve));
  }

  size_t AsksOf(const std::string& peer) const {
    return static_cast<size_t>(
        std::count_if(asks.begin(), asks.end(), [&](const auto& ask) { return ask.second == peer; }));
  }
  int64_t FirstAskOf(const std::string& peer) const {
    for (const auto& [at, who] : asks) {
      if (who == peer) {
        return at;
      }
    }
    return -1;
  }
};

/** `n` peer ids, nearest `target` first. */
std::vector<std::string> NearestFirst(const std::string& target, const int n, const int from = 100) {
  std::vector<std::string> ids;
  for (int i = from; i < from + n; ++i) {
    ids.push_back(Pid(i));
  }
  const DhtKey key = *DhtKeyOfPeerId(target);
  std::sort(ids.begin(), ids.end(), [&](const std::string& a, const std::string& b) {
    return DhtCloser(key, *DhtKeyOfPeerId(a), *DhtKeyOfPeerId(b));
  });
  return ids;
}

DhtLookupCandidate TableEntry(const std::string& id, const int net) {
  return {id, DhtKeyOfPeerId(id), Ma(id, net)};
}

/**
 * The shape a walk for a peer that moved meets: the target's own entry held down where it was (passed over at
 * seeding); a query peer seeded that never answers; three entries that answer no record and name only one another,
 * the query peer and the target where it was; beyond the seeds, an entry with the target's older record (whose only
 * address is the one held down) and one that names a peer holding the newer record, which the asker's table lacks.
 */
struct MovedPeer {
  World world;
  std::string old_addr;
  std::string query;
  std::vector<std::string> near; // the three seeded from the table
  std::string older;             // reserve: holds the older record
  std::string pointer;           // reserve: names `holder`
  std::string holder;            // holds the newer record; not in the table

  explicit MovedPeer(const int64_t older_delay_ms) {
    world.target = Pid(7);
    old_addr = Ma(world.target, 0);
    const std::vector<std::string> ids = NearestFirst(world.target, 7);
    holder = ids[0];
    query = ids[1];
    near = {ids[2], ids[3], ids[4]};
    older = ids[5];
    pointer = ids[6];
    for (const std::string& id : near) {
      World::Peer& peer = world.peers[id];
      peer.names.push_back({world.target, old_addr});
      peer.names.push_back({query, Ma(query, 1)});
      for (const std::string& other : near) {
        peer.names.push_back({other, Ma(other, 2)});
      }
    }
    world.peers[query] = World::Peer{9000, true, std::nullopt, {}}; // its dial outlasts the budget
    // Its record names the target only where it is held down: no way here.
    world.peers[older] = World::Peer{older_delay_ms, false, 1, {{world.target, old_addr}}, true};
    world.peers[pointer] = World::Peer{100, false, std::nullopt, {{holder, Ma(holder, 3)}}};
    world.peers[holder] = World::Peer{100, false, 2, {}};
  }

  /** The asker's table, nearest the target first. */
  std::vector<DhtContact> Table() const {
    std::vector<DhtContact> table;
    for (const std::string& id : {world.target, query, near[0], near[1], near[2], older, pointer}) {
      table.push_back({id, *DhtKeyOfPeerId(id), id == world.target ? old_addr : Ma(id, 2), 0});
    }
    return table;
  }
  /** Seeded as a walk seeds: the query peer, then the table's k (3); a query peer's entry takes a place unless `b`. */
  DhtTableSeeds Seeded(const bool b = true) const {
    const std::unordered_set<std::string> query_peers =
        b ? std::unordered_set<std::string>{query} : std::unordered_set<std::string>{};
    DhtTableSeeds seeded = DhtSeedFromTable(Table(), query_peers, 3, 3, [this](const DhtContact& contact) {
      return contact.peer_id == world.target ? DhtTableSeat::HeldDown : DhtTableSeat::Ask;
    });
    seeded.seeds.insert(seeded.seeds.begin(), DhtLookupCandidate{query, std::nullopt, {}});
    return seeded;
  }
  /** The target is held down where it was. */
  DhtLookup::SkipAt Skip() const {
    return [target = world.target, at = old_addr](const std::string& peer_id, const std::string& address) {
      return peer_id == target && address == at;
    };
  }
};

// The slow query peer gives up its place at kSlowAskMs and the last near entry is asked beside it; the two near peers
// that gave no answer (the target's own entry passed over, the slow query peer) draw two reserve entries: the first
// as soon as a slot frees, the second when the query peer turns slow. The second names the holder of the newer
// record, found well inside the budget. The older record answers after it (its holder is slow): it is let go.
TEST(DhtLookupSlowAskTest, NearPeersThatGaveNoAnswerDrawTheReserveAndTheWalkFindsTheRecord) {
  MovedPeer moved(/*older_delay_ms=*/2500);
  World& world = moved.world;
  DhtTableSeeds seeded = moved.Seeded();
  std::vector<std::string> seeds;
  for (const DhtLookupCandidate& seed : seeded.seeds) {
    seeds.push_back(seed.peer_key);
  }
  EXPECT_EQ(seeds, (std::vector<std::string>{moved.query, moved.query, moved.near[0], moved.near[1], moved.near[2]}))
      << "the query peer, its own table entry beside it (no place taken), and three table entries";
  EXPECT_EQ(seeded.reserve.passed_over, 1u) << "the target where it was";
  ASSERT_EQ(seeded.reserve.entries.size(), 2u);
  EXPECT_EQ(seeded.reserve.entries[0].peer_key, moved.older);
  world.Run(std::move(seeded.seeds), world.Limits(3, 3), std::move(seeded.reserve), moved.Skip());
  world.RunUntil(20'000);
  ASSERT_EQ(world.done_calls, 1u);
  ASSERT_TRUE(world.outcome->record.has_value());
  EXPECT_EQ(world.outcome->record->seq, 2) << "the newer record";
  EXPECT_EQ(world.FirstAskOf(moved.older), 100) << "drawn for the entry passed over, as the first answer freed a slot";
  EXPECT_EQ(world.FirstAskOf(moved.near[2]), DhtLookup::kSlowAskMs) << "asked beside the slow one";
  EXPECT_EQ(world.FirstAskOf(moved.pointer), DhtLookup::kSlowAskMs) << "drawn for the query peer, slow";
  EXPECT_EQ(world.done_at, DhtLookup::kSlowAskMs + 200) << "two ask times after the query peer turned slow";
  EXPECT_LT(world.done_at, DhtLookup::Limits{}.budget.count());
  EXPECT_EQ(world.outcome->asked, 7u) << "the four seeds, two from the reserve, and the holder";
  for (const std::string& id :
       {moved.query, moved.near[0], moved.near[1], moved.near[2], moved.older, moved.pointer, moved.holder}) {
    EXPECT_EQ(world.AsksOf(id), 1u) << id;
  }
}

// The older record first: its holder answers at once, long before the holder of the newer one is found. Its every
// way is held down here, so it does not end the walk, which goes on to the newer record.
TEST(DhtLookupSlowAskTest, AnOlderRecordWithNoWayHereFirstDoesNotEndTheWalk) {
  MovedPeer moved(/*older_delay_ms=*/100);
  World& world = moved.world;
  DhtTableSeeds seeded = moved.Seeded();
  world.Run(std::move(seeded.seeds), world.Limits(3, 3), std::move(seeded.reserve), moved.Skip());
  world.RunUntil(20'000);
  ASSERT_EQ(world.done_calls, 1u);
  ASSERT_TRUE(world.outcome->record.has_value());
  EXPECT_EQ(world.outcome->record->seq, 2) << "the newer record; done at " << world.done_at;
  EXPECT_EQ(world.done_at, DhtLookup::kSlowAskMs + 200);
}

/** One record, as a peer answers it. */
struct Answered {
  int64_t seq = 0;
  bool way = false;
  bool self = false;
};

/**
 * Six peers that each name all six, the walk (k 6) seeded with the nearest three: the nearest answers `first` at
 * 100 ms, the next `second` at 300 ms, the others no record at 400 ms.
 */
void RunTwoRecords(World& world, const Answered& first, const Answered& second, std::vector<std::string>& ids) {
  world.target = Pid(7);
  ids = NearestFirst(world.target, 6);
  for (const std::string& id : ids) {
    world.peers[id].delay_ms = 400;
    for (const std::string& other : ids) {
      world.peers[id].names.push_back({other, Ma(other, 1)});
    }
  }
  for (const auto& [id, record, at] : {std::tuple{ids[0], first, 100}, std::tuple{ids[1], second, 300}}) {
    World::Peer& peer = world.peers[id];
    peer.record_seq = record.seq;
    peer.no_way_here = !record.way;
    peer.self = record.self;
    peer.delay_ms = at;
  }
  world.Run({TableEntry(ids[0], 1), TableEntry(ids[1], 1), TableEntry(ids[2], 1)}, world.Limits(6, 3));
  world.RunUntil(20'000);
}

// A record with no way here is kept, the newest of them, and is the outcome when no other comes. One with a way ends
// the walk and is the outcome when it is the newest the walk has seen; an older one with a way, held, gives way to a
// newer one with none that comes before the end, and the walk asks on.
TEST(DhtLookupSlowAskTest, ARecordWithNoWayHereIsKeptAndOneWithAWayEndsTheWalk) {
  struct Case {
    Answered first;
    Answered second;
    int64_t seq;
    bool no_way_here;
    bool asks_on; // the farthest peer, known only from hints, is asked
  };
  const std::vector<Case> cases = {
      {{3, false}, {4, false}, 4, true, true}, // the newest of those with no way
      {{3, true}, {4, false}, 4, true, true},  // the older with a way, held, gives way to the newer
      {{3, false}, {4, true}, 4, false, false} // the newer with a way ends the walk
  };
  for (const Case& c : cases) {
    std::vector<std::string> ids;
    World world;
    RunTwoRecords(world, c.first, c.second, ids);
    const std::string shape = std::to_string(c.first.seq) + (c.first.way ? "+" : "-") + " then " +
                              std::to_string(c.second.seq) + (c.second.way ? "+" : "-");
    ASSERT_EQ(world.done_calls, 1u) << shape;
    ASSERT_TRUE(world.outcome->record.has_value()) << shape;
    EXPECT_EQ(world.outcome->record->seq, c.seq) << shape;
    EXPECT_EQ(world.outcome->no_way_here, c.no_way_here) << shape;
    EXPECT_EQ(world.AsksOf(ids[5]), c.asks_on ? 1u : 0u) << shape;
  }
}

// A record with a way older than one with none the walk has seen gives no way: its subject has said otherwise since.
// It is not taken, ends nothing, and the walk asks on; the newer one is the outcome. A self answer is taken at any seq.
TEST(DhtLookupSlowAskTest, ARecordWithAWayOlderThanOneWithNoneIsNotTaken) {
  for (const bool self : {false, true}) {
    std::vector<std::string> ids;
    World world;
    RunTwoRecords(world, {4, false}, {3, true, self}, ids);
    ASSERT_EQ(world.done_calls, 1u) << self;
    ASSERT_TRUE(world.outcome->record.has_value()) << self;
    EXPECT_EQ(world.outcome->record->seq, self ? 3 : 4) << self;
    EXPECT_EQ(world.outcome->no_way_here, !self) << self;
    EXPECT_EQ(world.AsksOf(ids[5]), self ? 0u : 1u) << "the walk asks on past the older one: " << self;
  }
}

// Near peers that all answer give the reserve nothing to cover: the walk asks its k-window and no more.
TEST(DhtLookupSlowAskTest, AWalkWhoseNearPeersAllAnswerDrawsNothingFromTheReserve) {
  World world;
  world.target = Pid(7);
  const std::vector<std::string> ids = NearestFirst(world.target, 6);
  for (size_t i = 0; i < 3; ++i) {
    for (size_t j = 0; j < 3; ++j) {
      world.peers[ids[i]].names.push_back({ids[j], Ma(ids[j], 1)});
    }
  }
  world.Run({TableEntry(ids[0], 1), TableEntry(ids[1], 1), TableEntry(ids[2], 1)}, world.Limits(3, 3),
            {{TableEntry(ids[3], 1), TableEntry(ids[4], 1), TableEntry(ids[5], 1)}, 0});
  world.RunUntil(20'000);
  ASSERT_EQ(world.done_calls, 1u);
  EXPECT_FALSE(world.outcome->record.has_value());
  EXPECT_EQ(world.outcome->asked, 3u) << "the k-window, and nothing more";
  EXPECT_EQ(world.asks.size(), 3u);
  EXPECT_EQ(world.done_at, 100);
  EXPECT_FALSE(world.outcome->not_looked);
}

// One reserve entry for each near peer that gave no answer, alpha at most however many gave none.
TEST(DhtLookupSlowAskTest, EachNearPeerThatGaveNoAnswerDrawsOneReserveEntryUpToAlpha) {
  struct Case {
    size_t passed_over;
    size_t failing; // of the three seeds
    size_t drawn;
  };
  for (const Case c : {Case{0, 0, 0}, Case{1, 0, 1}, Case{0, 1, 1}, Case{1, 1, 2}, Case{0, 3, 3}, Case{2, 3, 3}}) {
    World world;
    world.target = Pid(7);
    const std::vector<std::string> ids = NearestFirst(world.target, 9);
    for (size_t i = 0; i < ids.size(); ++i) {
      world.peers[ids[i]].fails = i < c.failing;
    }
    std::vector<DhtLookupCandidate> reserve;
    for (size_t i = 3; i < 9; ++i) {
      reserve.push_back(TableEntry(ids[i], 1));
    }
    world.Run({TableEntry(ids[0], 1), TableEntry(ids[1], 1), TableEntry(ids[2], 1)}, world.Limits(3, 3),
              {reserve, c.passed_over});
    world.RunUntil(20'000);
    ASSERT_EQ(world.done_calls, 1u);
    EXPECT_EQ(world.outcome->asked, 3 + c.drawn) << "passed over " << c.passed_over << ", failing " << c.failing;
    for (size_t i = 3; i < 9; ++i) {
      EXPECT_EQ(world.AsksOf(ids[i]), i < 3 + c.drawn ? 1u : 0u) << "nearest first; " << i;
    }
  }
}

// A walk that holds a record asks nobody new: a near peer that gave no answer draws nothing from the reserve then.
TEST(DhtLookupSlowAskTest, AWalkThatHoldsARecordDrawsNothingFromTheReserve) {
  World world;
  world.target = Pid(7);
  const std::vector<std::string> ids = NearestFirst(world.target, 6);
  world.peers[ids[0]] = World::Peer{200, true, std::nullopt, {}}; // gives no answer, after the record came
  world.peers[ids[1]].record_seq = 1;                             // the record, first
  world.peers[ids[2]].delay_ms = 500;                             // keeps the walk open while a slot is free
  std::vector<DhtLookupCandidate> reserve;
  for (size_t i = 3; i < 6; ++i) {
    reserve.push_back(TableEntry(ids[i], 1));
    world.peers[ids[i]] = World::Peer{};
  }
  world.Run({TableEntry(ids[0], 1), TableEntry(ids[1], 1), TableEntry(ids[2], 1)}, world.Limits(3, 3), {reserve, 1});
  world.RunUntil(20'000);
  ASSERT_EQ(world.done_calls, 1u);
  ASSERT_TRUE(world.outcome->record.has_value());
  EXPECT_EQ(world.outcome->asked, 3u) << "the seeds alone";
  EXPECT_EQ(world.done_at, 500);
}

// A slow ask's answer counts when it comes, in full and once: its record ends the walk, and its hints, its place
// among the closest and its count are taken once.
TEST(DhtLookupSlowAskTest, ASlowAsksLateAnswerCountsOnce) {
  for (const bool stop_at_record : {true, false}) {
    World world;
    world.target = Pid(7);
    const std::vector<std::string> ids = NearestFirst(world.target, 5);
    const std::string& slow = ids[0];
    const std::string& named = ids[1]; // only the slow one names it
    const std::vector<std::string> near(ids.begin() + 2, ids.end());
    world.peers[named] = World::Peer{};
    for (const std::string& id : near) {
      for (const std::string& other : near) {
        world.peers[id].names.push_back({other, Ma(other, 1)});
      }
    }
    world.peers[slow] = World::Peer{3000, false, 5, {{named, Ma(named, 1)}, {near[0], Ma(near[0], 1)}}};
    DhtLookup::Limits limits = world.Limits(3, 3);
    limits.stop_at_record = stop_at_record;
    world.Run({TableEntry(slow, 1), TableEntry(near[0], 1), TableEntry(near[1], 1), TableEntry(near[2], 1)}, limits);
    world.RunUntil(20'000);
    ASSERT_EQ(world.done_calls, 1u) << "stop at record " << stop_at_record;
    EXPECT_EQ(world.FirstAskOf(near[2]), DhtLookup::kSlowAskMs) << "asked beside the slow one";
    ASSERT_TRUE(world.outcome->record.has_value()) << "its late record counts";
    EXPECT_EQ(world.outcome->record->seq, 5);
    EXPECT_EQ(std::count(world.outcome->closest.begin(), world.outcome->closest.end(), slow), 1);
    EXPECT_EQ(world.outcome->closest.front(), slow) << "the nearest that answered";
    EXPECT_EQ(world.outcome->answered, stop_at_record ? 4u : 5u);
    EXPECT_EQ(world.AsksOf(named), stop_at_record ? 0u : 1u) << "its hint, followed once (a walk to the closest)";
    EXPECT_EQ(world.done_at, stop_at_record ? 3000 : 3100);
  }
}

// The walk's end (its outcome, and what its caller then keeps, such as a miss) comes once, after the reserve asks
// settled.
TEST(DhtLookupSlowAskTest, TheWalkEndsOnceAfterTheReserveAsksSettle) {
  World world;
  world.target = Pid(7);
  const std::vector<std::string> ids = NearestFirst(world.target, 6);
  for (size_t i = 0; i < 3; ++i) {
    world.peers[ids[i]].fails = true;
  }
  for (size_t i = 3; i < 6; ++i) {
    world.peers[ids[i]].delay_ms = 700;
  }
  std::vector<DhtLookupCandidate> reserve;
  for (size_t i = 3; i < 6; ++i) {
    reserve.push_back(TableEntry(ids[i], 1));
  }
  world.Run({TableEntry(ids[0], 1), TableEntry(ids[1], 1), TableEntry(ids[2], 1)}, world.Limits(3, 3), {reserve, 0});
  world.RunUntil(20'000);
  EXPECT_EQ(world.done_calls, 1u);
  EXPECT_EQ(world.done_at, 800) << "after the reserve's answers, not at the seeds' failures";
  EXPECT_FALSE(world.outcome->record.has_value());
  EXPECT_EQ(world.outcome->answered, 3u);
  EXPECT_EQ(world.outcome->asked, 6u);
}

// A server whose answers name many peers near the target that never answer: each turns slow and the next goes beside
// it, but the walk stays within max_asks and the budget, and the reserve within alpha.
TEST(DhtLookupSlowAskTest, HintsNamingDeadPeersStayWithinTheBounds) {
  for (const bool dead_fail_fast : {false, true}) {
    World world;
    world.target = Pid(7);
    const std::vector<std::string> ids = NearestFirst(world.target, 40);
    // Nearer than everyone else; fewer when they fail at once, so max_asks leaves the reserve its alpha.
    const std::vector<std::string> dead(ids.begin(), ids.begin() + (dead_fail_fast ? 20 : 25));
    const std::string& liar = ids[30];
    const std::vector<std::string> honest{ids[31], ids[32]};
    for (const std::string& id : dead) {
      world.peers[liar].names.push_back({id, Ma(id, 9)});
      world.peers[id] = World::Peer{dead_fail_fast ? 100 : 6300, true, std::nullopt, {}};
    }
    for (const std::string& id : honest) {
      world.peers[id].names = {{liar, Ma(liar, 1)}, {honest[0], Ma(honest[0], 1)}, {honest[1], Ma(honest[1], 1)}};
    }
    std::vector<DhtLookupCandidate> reserve;
    for (size_t i = 33; i < 40; ++i) {
      reserve.push_back(TableEntry(ids[i], 1));
      world.peers[ids[i]] = World::Peer{}; // answers, naming nobody
    }
    const DhtLookup::Limits limits = world.Limits(3, 3);
    world.Run({TableEntry(liar, 1), TableEntry(honest[0], 1), TableEntry(honest[1], 1)}, limits, {reserve, 0});
    world.RunUntil(100'000);
    ASSERT_EQ(world.done_calls, 1u) << "dead fail fast " << dead_fail_fast;
    EXPECT_LE(world.outcome->asked, limits.max_asks + DhtLookup::kRetriesPerLookup);
    for (const auto& [at, who] : world.asks) {
      EXPECT_LT(at, limits.budget.count()) << who << " asked past the budget";
    }
    size_t reserve_asked = 0;
    for (size_t i = 33; i < 40; ++i) {
      reserve_asked += world.AsksOf(ids[i]);
    }
    if (dead_fail_fast) {
      // Each fails at once: the walk goes through them alpha at a time, then draws alpha from the reserve, no more.
      EXPECT_EQ(world.asks.size(), 3u + 20u + 3u);
      EXPECT_EQ(reserve_asked, 3u) << "20 gave no answer: alpha are drawn";
      EXPECT_EQ(world.max_inflight, 3u);
    } else {
      // Each hangs as a dial to an address nobody answers at (about 6.3 s): alpha more every kSlowAskMs, to the budget.
      EXPECT_EQ(world.asks.size(), 3u + 18u) << "the seeds, then alpha at 0.1, 1.6, 3.1, 4.6, 6.1 and 7.6 s";
      EXPECT_EQ(reserve_asked, 0u) << "the dead ones are never all asked: the window always holds one fresh";
      EXPECT_EQ(world.max_inflight, 15u) << "five rounds of alpha open at once before the first settles";
      EXPECT_EQ(world.done_at, 7600 + 6300) << "the last asks settle";
    }
  }
}

// A table of dead entries: alpha more every kSlowAskMs, at most max_asks, none past the budget.
TEST(DhtLookupSlowAskTest, ATableOfDeadEntriesEndsByTheBudget) {
  World world;
  world.target = Pid(7);
  const std::vector<std::string> ids = NearestFirst(world.target, 30);
  std::vector<DhtLookupCandidate> seeds;
  for (size_t i = 0; i < 20; ++i) {
    seeds.push_back(TableEntry(ids[i], 1));
  }
  std::vector<DhtLookupCandidate> reserve;
  for (size_t i = 20; i < 23; ++i) {
    reserve.push_back(TableEntry(ids[i], 1));
  }
  for (const std::string& id : ids) {
    world.peers[id] = World::Peer{6300, true, std::nullopt, {}};
  }
  const DhtLookup::Limits limits = world.Limits(20, 3);
  world.Run(std::move(seeds), limits, {reserve, 0});
  world.RunUntil(100'000);
  ASSERT_EQ(world.done_calls, 1u);
  EXPECT_FALSE(world.outcome->record.has_value());
  EXPECT_EQ(world.outcome->answered, 0u);
  EXPECT_LE(world.outcome->asked, limits.max_asks);
  EXPECT_EQ(world.outcome->asked, 18u) << "alpha at 0, 1.5, 3, 4.5, 6 and 7.5 s";
  EXPECT_EQ(world.max_inflight, 15u);
  for (const auto& [at, who] : world.asks) {
    EXPECT_LT(at, limits.budget.count()) << who;
  }
  EXPECT_EQ(world.done_at, 7500 + 6300);
}

// A query peer's own table entry takes no seed place, but its address there reaches the lookup: when the query peer's
// configured dial fails, it is asked again at the table's address.
TEST(DhtTableSeedsTest, AQueryPeersTableAddressIsKeptToAskItAgainAt) {
  World world;
  world.target = Pid(7);
  const std::vector<std::string> ids = NearestFirst(world.target, 4);
  const std::string& query = ids[0];
  const std::string at_table = Ma(query, 2);
  world.peers[query] = World::Peer{100, false, 3, {}, false, at_table}; // answers only where the table names it
  for (size_t i = 1; i < 4; ++i) {
    for (size_t j = 1; j < 4; ++j) {
      world.peers[ids[i]].names.push_back({ids[j], Ma(ids[j], 1)});
    }
  }
  std::vector<DhtContact> table;
  for (const std::string& id : ids) {
    table.push_back({id, *DhtKeyOfPeerId(id), id == query ? at_table : Ma(id, 1), 0});
  }
  DhtTableSeeds seeded = DhtSeedFromTable(table, {query}, 3, 0, [](const DhtContact&) { return DhtTableSeat::Ask; });
  seeded.seeds.insert(seeded.seeds.begin(), DhtLookupCandidate{query, std::nullopt, {}}); // as Walk seeds it
  ASSERT_EQ(seeded.seeds.size(), 5u) << "the query peer, its table entry beside it, and three that took a place";
  world.Run(std::move(seeded.seeds), world.Limits(3, 3));
  world.RunUntil(20'000);
  ASSERT_EQ(world.done_calls, 1u);
  std::vector<std::string> query_asked_at;
  for (const auto& [who, at] : world.asked_at) {
    if (who == query) {
      query_asked_at.push_back(at);
    }
  }
  EXPECT_EQ(query_asked_at, (std::vector<std::string>{"", at_table}))
      << "its configured dial, then (once that failed) the table's address";
  ASSERT_TRUE(world.outcome->record.has_value()) << "it answered there";
  EXPECT_EQ(world.outcome->record->seq, 3);
}

// A walk's table seeds (docs/DHT.md § 4.4): an entry passed over leaves its place to the next; a held-down one met
// before the last seed counts as a near peer that gave no answer; the reserve is the next ones, up to its size.
TEST(DhtTableSeedsTest, PassedOverEntriesLeaveTheirPlaceAndHeldDownOnesNearTheTargetAreCounted) {
  const std::string target = Pid(7);
  const std::vector<std::string> ids = NearestFirst(target, 11);
  std::vector<DhtContact> table;
  for (const std::string& id : ids) {
    table.push_back({id, *DhtKeyOfPeerId(id), Ma(id, 1), 0});
  }
  // 0 held down, 1 a query peer (seeded as one already: beside the seeds, no place taken), 2 asked elsewhere, 3
  // seeded, 4 held down, 5 in cooldown, 6 seeded; then the reserve: 7 held down (beyond the seeds: not counted), 8 a
  // query peer (beside the seeds, no place in the reserve taken), 9 and 10.
  const auto seat = [&ids](DhtContact& contact) {
    const size_t at = static_cast<size_t>(std::find(ids.begin(), ids.end(), contact.peer_id) - ids.begin());
    if (at == 0 || at == 4 || at == 7) {
      return DhtTableSeat::HeldDown;
    }
    if (at == 5) {
      return DhtTableSeat::Skip;
    }
    if (at == 2) {
      contact.multiaddr = Ma(contact.peer_id, 2);
    }
    return DhtTableSeat::Ask;
  };
  const std::unordered_set<std::string> query_peers{ids[1], ids[8]};
  const DhtTableSeeds seeded = DhtSeedFromTable(table, query_peers, 3, 2, seat);
  ASSERT_EQ(seeded.seeds.size(), 5u);
  EXPECT_EQ(seeded.seeds[0].peer_key, ids[1]);
  EXPECT_EQ(seeded.seeds[0].hint_addr, Ma(ids[1], 1)) << "its table address, for the lookup to keep";
  EXPECT_EQ(seeded.seeds[1].peer_key, ids[2]);
  EXPECT_EQ(seeded.seeds[1].hint_addr, Ma(ids[2], 2)) << "asked where the judge said";
  EXPECT_EQ(seeded.seeds[2].peer_key, ids[3]);
  EXPECT_EQ(seeded.seeds[3].peer_key, ids[6]);
  EXPECT_EQ(seeded.seeds[4].peer_key, ids[8]);
  EXPECT_EQ(seeded.reserve.passed_over, 2u) << "held down near the target; not the one in cooldown";
  ASSERT_EQ(seeded.reserve.entries.size(), 2u);
  EXPECT_EQ(seeded.reserve.entries[0].peer_key, ids[9]);
  EXPECT_EQ(seeded.reserve.entries[1].peer_key, ids[10]);

  const DhtTableSeeds no_reserve = DhtSeedFromTable(table, query_peers, 3, 0, seat);
  EXPECT_EQ(no_reserve.seeds.size(), 4u) << "the query peer's entry, and three that took a place";
  EXPECT_TRUE(no_reserve.reserve.entries.empty()) << "a walk to the closest keeps none";
}

} // namespace
} // namespace pp::mesh
