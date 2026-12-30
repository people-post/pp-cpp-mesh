// The iterative lookup over a simulated network (docs/DHT.md § 4.4, § 5).
#include "mesh/dht/client/DhtLookup.h"
#include "mesh/dht/DhtRoutingTable.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

std::string Pid(int i) {
  static const std::string alphabet = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
  std::string tail;
  do {
    tail += alphabet[static_cast<size_t>(i % 58)];
    i /= 58;
  } while (i > 0);
  return "QmNode" + tail;
}

std::string Ma(int i) {
  return "/ip4/10." + std::to_string(i / 250) + "." + std::to_string(i % 250) + ".1/udp/1/adp/2/p2p/" + Pid(i);
}

/** n nodes, each with a full Kademlia table of the others; a record for `target` at its k closest. */
struct Network {
  struct Node {
    std::unique_ptr<DhtRoutingTable> table;
    bool holds_record = false;
    bool liar = false; // answers with made-up hints, never the record
    int64_t seq = 1;   // the record it holds
  };
  std::map<std::string, Node> nodes;
  std::string target;
  size_t answered_asks = 0;

  Network(int n, int target_index, size_t holders) {
    for (int i = 0; i < n; ++i) {
      nodes[Pid(i)].table = std::make_unique<DhtRoutingTable>(Pid(i));
    }
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        (void)nodes[Pid(i)].table->NoteHeard(Pid(j), Ma(j), 0);
      }
    }
    target = Pid(target_index);
    std::vector<std::string> ids;
    for (const auto& [id, node] : nodes) {
      ids.push_back(id);
    }
    const DhtKey key = *DhtKeyOfPeerId(target);
    std::sort(ids.begin(), ids.end(), [&](const std::string& a, const std::string& b) {
      return DhtCloser(key, *DhtKeyOfPeerId(a), *DhtKeyOfPeerId(b));
    });
    for (size_t i = 0; i < holders && i < ids.size(); ++i) {
      nodes[ids[i]].holds_record = true;
    }
  }

  PeerRoutingRecord Record(int64_t seq = 1) const {
    PeerRoutingRecord record;
    record.peer_id = target;
    record.seq = seq;
    return record;
  }

  void Answer(const DhtLookupCandidate& asked, const DhtLookup::AnswerCb& answer) {
    const auto it = nodes.find(asked.peer_key);
    if (it == nodes.end()) {
      answer(std::nullopt); // nobody there
      return;
    }
    ++answered_asks;
    DhtLookupAnswer out;
    if (it->second.liar) {
      for (int i = 0; i < 8; ++i) {
        const int ghost = 100000 + static_cast<int>(answered_asks) * 8 + i; // a real-looking PeerId nobody has
        out.closer.push_back({Pid(ghost), Ma(ghost)});
      }
      answer(std::move(out));
      return;
    }
    if (it->second.holds_record || asked.peer_key == target) {
      out.record = Record(it->second.seq);
      out.self_answer = asked.peer_key == target;
    }
    for (DhtContact& c : it->second.table->Closest(*DhtKeyOfPeerId(target), kDhtCloserPeers)) {
      out.closer.push_back({c.peer_id, c.multiaddr});
    }
    answer(std::move(out));
  }
};

DhtLookup::Outcome RunInline(Network& net, std::vector<DhtLookupCandidate> seeds, DhtLookup::Limits limits = {}) {
  std::optional<DhtLookup::Outcome> outcome;
  DhtLookup::Run(
      net.target, std::move(seeds), limits,
      [&](const DhtLookupCandidate& c, DhtLookup::AnswerCb answer) { net.Answer(c, answer); },
      [](const std::string&) { return false; }, [&](DhtLookup::Outcome o) { outcome = std::move(o); });
  EXPECT_TRUE(outcome.has_value()) << "an inline lookup finishes before Run returns";
  return outcome.value_or(DhtLookup::Outcome{});
}

/** Seeds: three nodes the asker happens to know, far from the target. */
std::vector<DhtLookupCandidate> FarSeeds(const Network& net) {
  std::vector<std::string> ids;
  for (const auto& [id, node] : net.nodes) {
    if (!node.holds_record && id != net.target) {
      ids.push_back(id);
    }
  }
  const DhtKey key = *DhtKeyOfPeerId(net.target);
  std::sort(ids.begin(), ids.end(), [&](const std::string& a, const std::string& b) {
    return DhtCloser(key, *DhtKeyOfPeerId(b), *DhtKeyOfPeerId(a)); // farthest first
  });
  return {{ids[0], std::nullopt, {}}, {ids[1], std::nullopt, {}}, {ids[2], std::nullopt, {}}};
}

TEST(DhtLookupTest, FindsARecordHeldNearItsKeyFromFarAway) {
  for (const int target : {7, 42, 133, 190}) {
    Network net(200, target, 20);
    const auto outcome = RunInline(net, FarSeeds(net));
    ASSERT_TRUE(outcome.record.has_value()) << "target " << target;
    EXPECT_EQ(outcome.record->peer_id, net.target);
    EXPECT_LE(outcome.asked, 12u) << "O(log n) asks, not a sweep";
  }
}

// After a miss (docs/DHT.md § 4.4): a record at or below the floor is none found. The walk goes on past the holders
// of the old one to the closest, where the newer is; with nothing newer anywhere, it ends with no record, looked
// everywhere it would have.
TEST(DhtLookupTest, ARecordAtTheFloorIsNoneFoundAndTheWalkGoesOn) {
  Network net(200, 42, 20);
  const DhtKey key = *DhtKeyOfPeerId(net.target);
  std::vector<std::string> holders;
  net.nodes.erase(net.target); // its own answer is not there to find
  for (const auto& [id, node] : net.nodes) {
    if (node.holds_record) {
      holders.push_back(id);
    }
  }
  std::sort(holders.begin(), holders.end(), [&](const std::string& a, const std::string& b) {
    return DhtCloser(key, *DhtKeyOfPeerId(a), *DhtKeyOfPeerId(b));
  });
  for (size_t i = 1; i < holders.size(); ++i) {
    net.nodes[holders[i]].seq = 1; // the old record: all but the closest holder
  }
  net.nodes[holders[0]].seq = 2;

  const auto plain = RunInline(net, FarSeeds(net));
  ASSERT_TRUE(plain.record.has_value());
  EXPECT_EQ(plain.record->seq, 1) << "without a floor the first holder met ends it";

  DhtLookup::Limits after_miss;
  after_miss.seq_floor = 1;
  const auto past = RunInline(net, FarSeeds(net), after_miss);
  ASSERT_TRUE(past.record.has_value()) << "walked on to the closest";
  EXPECT_EQ(past.record->seq, 2);

  net.nodes[holders[0]].seq = 1;
  const auto none = RunInline(net, FarSeeds(net), after_miss);
  EXPECT_FALSE(none.record.has_value()) << "at the floor everywhere: none found";
  EXPECT_GT(none.answered, 0u);
  EXPECT_FALSE(none.not_looked);
}

TEST(DhtLookupTest, NoRecordAnywhereEndsAfterTheClosestAnswered) {
  Network net(200, 5, 0);
  net.nodes.erase(net.target); // the target is not in the network either
  const auto outcome = RunInline(net, FarSeeds(net));
  EXPECT_FALSE(outcome.record.has_value());
  EXPECT_GT(outcome.answered, 0u);
  EXPECT_LE(outcome.asked, DhtLookup::Limits{}.max_asks);
}

TEST(DhtLookupTest, LiarsWithMadeUpHintsDoNotStopIt) {
  Network net(200, 99, 20);
  int i = 0;
  for (auto& [id, node] : net.nodes) {
    if (!node.holds_record && id != net.target && i++ % 5 == 0) {
      node.liar = true; // a fifth of the network
    }
  }
  const auto seeds = FarSeeds(net);
  net.nodes[seeds[0].peer_key].liar = true; // two of the three seeds lie too
  net.nodes[seeds[1].peer_key].liar = true;
  net.nodes[seeds[2].peer_key].liar = false;
  const auto outcome = RunInline(net, seeds);
  ASSERT_TRUE(outcome.record.has_value());
  EXPECT_LE(outcome.asked, DhtLookup::Limits{}.max_asks);
}

TEST(DhtLookupTest, WithoutHintsOnlyTheSeedsAreAsked) {
  Network net(200, 99, 20);
  DhtLookup::Limits limits;
  limits.follow_hints = false;
  const auto outcome = RunInline(net, FarSeeds(net), limits);
  EXPECT_FALSE(outcome.record.has_value()) << "far seeds do not hold it";
  EXPECT_EQ(outcome.asked, 3u);
}

TEST(DhtLookupTest, AskedSeedsAreSkippedAndNonPeerIdKeysAreStillAsked) {
  Network net(50, 3, 20);
  std::vector<std::string> asked;
  std::optional<DhtLookup::Outcome> outcome;
  DhtLookup::Limits limits;
  limits.follow_hints = false;
  DhtLookup::Run(
      net.target, {{"seed", std::nullopt, {}}, {"seed", std::nullopt, {}}, {Pid(0), std::nullopt, {}}}, limits,
      [&](const DhtLookupCandidate& c, DhtLookup::AnswerCb answer) {
        asked.push_back(c.peer_key);
        answer(DhtLookupAnswer{});
      },
      {}, [&](DhtLookup::Outcome o) { outcome = std::move(o); });
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(asked.size(), 2u) << "the duplicate seed is asked once";
  EXPECT_EQ(std::count(asked.begin(), asked.end(), "seed"), 1);
}

// Answers arrive later (a real network): at most alpha asks are ever in flight, and a self
// answer wins over another's record with a higher seq.
TEST(DhtLookupTest, AtMostAlphaInFlightAndASelfAnswerWins) {
  Network net(200, 77, 20);
  std::deque<std::pair<DhtLookupCandidate, DhtLookup::AnswerCb>> pending;
  size_t max_inflight = 0;
  std::optional<DhtLookup::Outcome> outcome;
  auto seeds = FarSeeds(net);
  seeds.push_back({net.target, std::nullopt, {}});
  DhtLookup::Run(
      net.target, std::move(seeds), {},
      [&](const DhtLookupCandidate& c, DhtLookup::AnswerCb answer) {
        pending.emplace_back(c, std::move(answer));
        max_inflight = std::max(max_inflight, pending.size());
      },
      {}, [&](DhtLookup::Outcome o) { outcome = std::move(o); });
  while (!pending.empty()) {
    auto [c, answer] = std::move(pending.front());
    pending.pop_front();
    if (c.peer_key == net.target) {
      DhtLookupAnswer self;
      self.record = net.Record(1);
      self.self_answer = true;
      answer(std::move(self));
    } else {
      DhtLookupAnswer other;
      other.record = net.Record(9);
      answer(std::move(other));
    }
  }
  ASSERT_TRUE(outcome.has_value());
  ASSERT_TRUE(outcome->record.has_value());
  EXPECT_EQ(outcome->record->seq, 1) << "the subject's own answer";
  EXPECT_LE(max_inflight, DhtLookup::Limits{}.alpha);
}

// Publishing walks to the k closest even when someone already holds a record for the key.
TEST(DhtLookupTest, AWalkGoesOnPastARecordAndNamesTheClosestThatAnswered) {
  Network net(200, 61, 20);
  const DhtLookup::Limits walk = DhtLookup::Limits::WalkToClosest();
  const auto outcome = RunInline(net, FarSeeds(net), walk);
  ASSERT_EQ(outcome.closest.size(), walk.k) << "asked " << outcome.asked << " answered " << outcome.answered;
  std::vector<std::string> ids;
  for (const auto& [id, node] : net.nodes) {
    ids.push_back(id);
  }
  const DhtKey key = *DhtKeyOfPeerId(net.target);
  std::sort(ids.begin(), ids.end(), [&](const std::string& a, const std::string& b) {
    return DhtCloser(key, *DhtKeyOfPeerId(a), *DhtKeyOfPeerId(b));
  });
  ids.resize(walk.k);
  EXPECT_EQ(outcome.closest, ids) << "exactly the network's k closest, closest first (asked " << outcome.asked << ")";
  EXPECT_LE(outcome.asked, walk.max_asks);
}

TEST(DhtLookupTest, ASmallerKWalksToFewer) {
  Network net(200, 61, 4);
  const DhtLookup::Limits walk = DhtLookup::Limits::WalkToClosest(4);
  EXPECT_EQ(walk.max_asks, DhtLookup::Limits{}.max_asks) << "never fewer asks than a lookup";
  const auto outcome = RunInline(net, FarSeeds(net), walk);
  ASSERT_EQ(outcome.closest.size(), 4u);
  const DhtKey key = *DhtKeyOfPeerId(net.target);
  for (const auto& [id, node] : net.nodes) {
    if (std::find(outcome.closest.begin(), outcome.closest.end(), id) == outcome.closest.end()) {
      EXPECT_FALSE(DhtCloser(key, *DhtKeyOfPeerId(id), *DhtKeyOfPeerId(outcome.closest.back())))
          << id << " is closer than the 4th found";
    }
  }
}

TEST(DhtLookupTest, TheClosestListHasOnlyThoseThatAnswered) {
  Network net(60, 11, 20);
  const auto seeds = FarSeeds(net);
  const std::string silent = seeds[1].peer_key;
  std::optional<DhtLookup::Outcome> outcome;
  DhtLookup::Limits limits;
  limits.follow_hints = false;
  DhtLookup::Run(
      net.target, seeds, limits,
      [&](const DhtLookupCandidate& c, DhtLookup::AnswerCb answer) {
        if (c.peer_key == silent) {
          answer(std::nullopt);
        } else {
          answer(DhtLookupAnswer{});
        }
      },
      {}, [&](DhtLookup::Outcome o) { outcome = std::move(o); });
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(outcome->closest.size(), 2u);
  EXPECT_EQ(std::count(outcome->closest.begin(), outcome->closest.end(), silent), 0);
}

// A contact that moved: the table still dials its old address and fails. A hint naming it at its new address is
// asked once more there, so its own answer is not lost to the stale one.
TEST(DhtLookupTest, AContactThatFailedIsAskedAgainAtTheAddressAHintGives) {
  const std::string target = Pid(7);
  const std::string old_addr = Ma(7);
  const std::string new_addr = "/ip4/10.9.9.9/udp/1/adp/2/p2p/" + target;
  const std::string helper = Pid(8);
  std::vector<std::string> dialled;
  DhtLookup::Limits limits = DhtLookup::Limits::ForK(3);
  std::optional<DhtLookup::Outcome> outcome;
  DhtLookup::Run(
      target, {{target, DhtKeyOfPeerId(target), old_addr}, {helper, DhtKeyOfPeerId(helper), Ma(8)}}, limits,
      [&](const DhtLookupCandidate& asked, const DhtLookup::AnswerCb& answer) {
        dialled.push_back(asked.peer_key + " " + asked.hint_addr);
        if (asked.peer_key == target) {
          if (asked.hint_addr != new_addr) {
            answer(std::nullopt); // nobody at the old address
            return;
          }
          DhtLookupAnswer own;
          own.record = PeerRoutingRecord{};
          own.record->peer_id = target;
          own.record->seq = 2;
          own.self_answer = true;
          answer(std::move(own));
          return;
        }
        DhtLookupAnswer hints;
        hints.closer.push_back(DhtCloserPeer{target, new_addr});
        answer(std::move(hints));
      },
      {}, [&](DhtLookup::Outcome done) { outcome = std::move(done); });
  ASSERT_TRUE(outcome.has_value());
  ASSERT_TRUE(outcome->record.has_value()) << "asked: " << dialled.size();
  EXPECT_EQ(outcome->record->seq, 2);
  EXPECT_EQ(std::count(dialled.begin(), dialled.end(), target + " " + new_addr), 1);
}

// A walk's failed asks (Outcome::failed, what § 4.2's ping after a walk reads): a peer whose every ask failed, and no
// other: not one that answered, not one asked again at a hint's address that answered there, not one this host
// refused itself.
TEST(DhtLookupTest, TheFailedListHasOnlyPeersWhoseEveryAskFailed) {
  const std::string target = Pid(7);
  const std::string helper = Pid(8);
  const std::string gone = Pid(9);
  const std::string refused = Pid(10);
  const std::string moved = Pid(11);
  const std::string moved_to = "/ip4/10.9.9.11/udp/1/adp/2/p2p/" + moved;
  std::optional<DhtLookup::Outcome> outcome;
  DhtLookup::Run(
      target,
      {{helper, DhtKeyOfPeerId(helper), Ma(8)},
       {gone, DhtKeyOfPeerId(gone), Ma(9)},
       {refused, DhtKeyOfPeerId(refused), Ma(10)},
       {moved, DhtKeyOfPeerId(moved), Ma(11)}},
      DhtLookup::Limits::ForK(4),
      [&](const DhtLookupCandidate& asked, const DhtLookup::AnswerCb& answer) {
        if (asked.peer_key == refused) {
          answer(DhtLookupReply::NotAsked());
        } else if (asked.peer_key == gone || (asked.peer_key == moved && asked.hint_addr != moved_to)) {
          answer(std::nullopt);
        } else if (asked.peer_key == helper) {
          DhtLookupAnswer hints;
          hints.closer.push_back(DhtCloserPeer{moved, moved_to});
          answer(std::move(hints));
        } else {
          answer(DhtLookupAnswer{});
        }
      },
      {}, [&](DhtLookup::Outcome done) { outcome = std::move(done); });
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(outcome->answered, 2u) << "the helper, and the moved peer at its new address";
  EXPECT_EQ(outcome->not_asked, 1u);
  EXPECT_EQ(outcome->failed, std::vector<std::string>{gone});
}

// An ask this host refused itself (its link caps, the help pace) says nothing about the peer: it is not failed, so a
// hint naming it elsewhere spends no retry on it, whether the hint comes before the refusal or after.
TEST(DhtLookupTest, APeerNotAskedIsNotAskedAgainAtTheAddressAHintGives) {
  const std::string target = Pid(7);
  const std::string new_addr = "/ip4/10.9.9.9/udp/1/adp/2/p2p/" + target;
  const std::string helper = Pid(8);
  for (const bool hint_first : {false, true}) {
    std::deque<std::pair<DhtLookupCandidate, DhtLookup::AnswerCb>> pending;
    std::vector<std::string> target_asks;
    std::optional<DhtLookup::Outcome> outcome;
    DhtLookup::Run(
        target, {{target, DhtKeyOfPeerId(target), Ma(7)}, {helper, DhtKeyOfPeerId(helper), Ma(8)}},
        DhtLookup::Limits::ForK(3),
        [&](const DhtLookupCandidate& asked, DhtLookup::AnswerCb answer) {
          if (asked.peer_key == target) {
            target_asks.push_back(asked.hint_addr);
          }
          pending.emplace_back(asked, std::move(answer));
        },
        {}, [&](DhtLookup::Outcome done) { outcome = std::move(done); });
    ASSERT_EQ(pending.size(), 2u);
    const auto answer = [&](const std::string& who) {
      const auto it =
          std::find_if(pending.begin(), pending.end(), [&](const auto& p) { return p.first.peer_key == who; });
      ASSERT_NE(it, pending.end());
      auto cb = std::move(it->second);
      pending.erase(it);
      if (who == target) {
        cb(DhtLookupReply::NotAsked());
        return;
      }
      DhtLookupAnswer hints;
      hints.closer.push_back(DhtCloserPeer{target, new_addr});
      cb(std::move(hints));
    };
    answer(hint_first ? helper : target);
    answer(hint_first ? target : helper);
    while (!pending.empty()) { // nothing else is due; settle whatever was asked
      auto cb = std::move(pending.front().second);
      pending.pop_front();
      cb(std::nullopt);
    }
    ASSERT_TRUE(outcome.has_value()) << "hint first: " << hint_first;
    EXPECT_EQ(target_asks.size(), 1u) << "hint first: " << hint_first;
    EXPECT_EQ(outcome->not_asked, 1u);
    EXPECT_EQ(outcome->answered, 1u);
    EXPECT_TRUE(outcome->not_looked) << "one of its closest went unasked: no record is no miss";
  }
}

// The k closest a walk ends on are those that have not failed (a stale table often has several): a peer not asked
// behind them is still one of its closest, and no record then is no miss. Behind k that answered, it is not.
TEST(DhtLookupTest, APeerNotAskedBehindTheFailedClosestIsStillNotLooked) {
  const std::string target = Pid(7);
  std::vector<std::string> ids;
  for (int i = 20; i < 27; ++i) {
    ids.push_back(Pid(i));
  }
  const DhtKey key = *DhtKeyOfPeerId(target);
  std::sort(ids.begin(), ids.end(), [&](const std::string& a, const std::string& b) {
    return DhtCloser(key, *DhtKeyOfPeerId(a), *DhtKeyOfPeerId(b)); // closest first
  });
  // Known at first: positions 3 to 6, the 3rd refused here. Their answers name 0 to 2, closer; those fail, or answer.
  std::vector<DhtLookupCandidate> seeds;
  for (size_t at = 3; at < ids.size(); ++at) {
    seeds.push_back({ids[at], std::nullopt, {}});
  }
  for (const bool closest_fail : {true, false}) {
    std::optional<DhtLookup::Outcome> outcome;
    DhtLookup::Run(
        target, seeds, DhtLookup::Limits::ForK(3),
        [&](const DhtLookupCandidate& asked, DhtLookup::AnswerCb answer) {
          const size_t at = static_cast<size_t>(std::find(ids.begin(), ids.end(), asked.peer_key) - ids.begin());
          if (at == 3) {
            answer(DhtLookupReply::NotAsked());
          } else if (at < 3) {
            answer(closest_fail ? DhtLookupReply(std::nullopt) : DhtLookupReply(DhtLookupAnswer{}));
          } else {
            DhtLookupAnswer hints;
            for (size_t closer = 0; closer < 3; ++closer) {
              hints.closer.push_back(DhtCloserPeer{ids[closer], Ma(20 + static_cast<int>(closer))});
            }
            answer(std::move(hints));
          }
        },
        {}, [&](DhtLookup::Outcome done) { outcome = std::move(done); });
    ASSERT_TRUE(outcome.has_value()) << "closest fail: " << closest_fail;
    EXPECT_FALSE(outcome->record.has_value());
    EXPECT_EQ(outcome->not_asked, 1u);
    EXPECT_EQ(outcome->answered, closest_fail ? 3u : 6u);
    EXPECT_EQ(outcome->not_looked, closest_fail) << "closest fail: " << closest_fail;
  }
}

// Hints are not signed: a lying server chooses where a retry dials. So never twice at one address, and at most
// kRetriesPerLookup retries a lookup, however many addresses hints name.
TEST(DhtLookupTest, AFailedContactIsAskedAgainAFewTimesAtMost) {
  const std::string target = Pid(7);
  const auto addr = [&](int i) { return "/ip4/10.9.9." + std::to_string(i) + "/udp/1/adp/2/p2p/" + target; };
  std::vector<DhtLookupCandidate> seeds{{target, DhtKeyOfPeerId(target), addr(0)}};
  for (int i = 1; i <= 5; ++i) {
    seeds.push_back({Pid(10 + i), DhtKeyOfPeerId(Pid(10 + i)), Ma(10 + i)});
  }
  std::vector<std::string> target_asks;
  int helper_answers = 0;
  DhtLookup::Limits limits = DhtLookup::Limits::ForK(8);
  limits.alpha = 1; // one at a time: each helper's hint arrives after the target's last failure
  std::optional<DhtLookup::Outcome> outcome;
  DhtLookup::Run(
      target, std::move(seeds), limits,
      [&](const DhtLookupCandidate& asked, const DhtLookup::AnswerCb& answer) {
        if (asked.peer_key == target) {
          target_asks.push_back(asked.hint_addr);
          answer(std::nullopt); // never there
          return;
        }
        ++helper_answers;
        DhtLookupAnswer hints; // the old address again, and one new one each
        hints.closer.push_back(DhtCloserPeer{target, addr(0)});
        hints.closer.push_back(DhtCloserPeer{target, addr(helper_answers)});
        answer(std::move(hints));
      },
      {}, [&](DhtLookup::Outcome done) { outcome = std::move(done); });
  ASSERT_TRUE(outcome.has_value());
  EXPECT_FALSE(outcome->record.has_value());
  EXPECT_EQ(helper_answers, 5);
  ASSERT_EQ(target_asks.size(), 1 + DhtLookup::kRetriesPerLookup);
  EXPECT_EQ(std::count(target_asks.begin(), target_asks.end(), addr(0)), 1) << "never twice at one address";
  EXPECT_EQ(outcome->asked, 5 + 1 + DhtLookup::kRetriesPerLookup);
}

// Retries never take the turn of a peer not yet asked: they are counted apart from max_asks and go with the slots
// left. Here max_asks is spent on first asks, and the retries still go. The helpers' hints arrive while the moved
// peers' asks are still open (answers come inline): kept, and used when those asks fail.
TEST(DhtLookupTest, RetriesLeaveThePeersNeverAskedTheirTurn) {
  const std::string target = Pid(7);
  // The three closest to the target fail where the seeds name them; the rest are farther.
  std::vector<std::string> ids;
  for (int i = 0; i < 40; ++i) {
    if (Pid(i) != target) {
      ids.push_back(Pid(i));
    }
  }
  const DhtKey key = *DhtKeyOfPeerId(target);
  std::sort(ids.begin(), ids.end(), [&](const std::string& a, const std::string& b) {
    return DhtCloser(key, *DhtKeyOfPeerId(a), *DhtKeyOfPeerId(b));
  });
  const std::set<std::string> moved(ids.begin(), ids.begin() + 3);
  const auto moved_to = [](const std::string& id) { return "/ip4/10.9.9.9/udp/1/adp/2/p2p/" + id; };
  std::vector<DhtLookupCandidate> seeds;
  for (size_t i = 0; i < 9; ++i) {
    seeds.push_back({ids[i], DhtKeyOfPeerId(ids[i]), "/ip4/10.1.1.1/udp/1/adp/2/p2p/" + ids[i]});
  }
  DhtLookup::Limits limits = DhtLookup::Limits::ForK(8);
  limits.max_asks = 6;
  std::vector<std::string> first_asked;
  std::vector<std::string> asked_again;
  std::optional<DhtLookup::Outcome> outcome;
  DhtLookup::Run(
      target, std::move(seeds), limits,
      [&](const DhtLookupCandidate& asked, const DhtLookup::AnswerCb& answer) {
        (asked.after_failure ? asked_again : first_asked).push_back(asked.peer_key);
        if (moved.contains(asked.peer_key)) {
          answer(std::nullopt); // gone from there, and not answering where it went either
          return;
        }
        DhtLookupAnswer hints;
        for (const std::string& id : moved) {
          hints.closer.push_back(DhtCloserPeer{id, moved_to(id)});
        }
        answer(std::move(hints));
      },
      {}, [&](DhtLookup::Outcome done) { outcome = std::move(done); });
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(first_asked.size(), limits.max_asks) << "every first ask went, none taken by a retry";
  for (size_t i = 0; i < limits.max_asks; ++i) {
    EXPECT_NE(std::find(first_asked.begin(), first_asked.end(), ids[i]), first_asked.end()) << i;
  }
  EXPECT_EQ(asked_again.size(), DhtLookup::kRetriesPerLookup);
  EXPECT_EQ(std::set<std::string>(asked_again.begin(), asked_again.end()), moved);
  EXPECT_EQ(outcome->asked, limits.max_asks + DhtLookup::kRetriesPerLookup);
}

// The addresses kept for one peer from hints, before its ask settles: one from each server, kHintedPerPeer at most,
// in order of arrival. A server that answers first and names many cannot fill them and crowd out the true one, and
// the retry asks first where the most servers said it is.
TEST(DhtLookupTest, EachServerKeepsAtMostOneAddressForAPeer) {
  const std::string target = Pid(7);
  const auto addr = [&](int i) { return "/ip4/10.9.9." + std::to_string(i) + "/udp/1/adp/2/p2p/" + target; };
  const std::string liar = Pid(20);
  const std::vector<std::string> honest{Pid(21), Pid(22)};
  const std::vector<std::string> late{Pid(23), Pid(24)};
  std::vector<DhtLookupCandidate> seeds{{target, DhtKeyOfPeerId(target), addr(0)}};
  for (const std::string& id : {liar, honest[0], honest[1], late[0], late[1]}) {
    seeds.push_back({id, DhtKeyOfPeerId(id), "/ip4/10.1.1.1/udp/1/adp/2/p2p/" + id});
  }
  // Every first ask waits; the test answers them in the order it chooses.
  std::map<std::string, DhtLookup::AnswerCb> waiting;
  std::vector<std::string> target_asks;
  DhtLookup::Limits limits = DhtLookup::Limits::ForK(8);
  limits.alpha = 8;
  std::optional<DhtLookup::Outcome> outcome;
  DhtLookup::Run(
      target, std::move(seeds), limits,
      [&](const DhtLookupCandidate& asked, const DhtLookup::AnswerCb& answer) {
        if (asked.peer_key != target || asked.hint_addr == addr(0)) {
          if (asked.peer_key == target) {
            target_asks.push_back(asked.hint_addr);
          }
          waiting[asked.peer_key] = answer;
          return;
        }
        target_asks.push_back(asked.hint_addr);
        if (asked.hint_addr != addr(9)) {
          answer(std::nullopt); // nobody there
          return;
        }
        DhtLookupAnswer own;
        own.record = PeerRoutingRecord{};
        own.record->peer_id = target;
        own.self_answer = true;
        answer(std::move(own));
      },
      {}, [&](DhtLookup::Outcome done) { outcome = std::move(done); });
  ASSERT_EQ(waiting.size(), 6u);
  const auto hint = [&](const std::string& from, std::vector<int> at) {
    DhtLookupAnswer hints;
    for (const int i : at) {
      hints.closer.push_back(DhtCloserPeer{target, addr(i)});
    }
    waiting.at(from)(std::move(hints));
  };
  hint(liar, {1, 2, 3, 4, 5}); // first, and many: one is kept
  hint(honest[0], {9});        // where it is
  hint(honest[1], {9});        // the same again: named by two
  hint(late[0], {8});          // the third kept
  hint(late[1], {6});          // full: dropped
  ASSERT_FALSE(outcome.has_value());
  waiting.at(target)(std::nullopt); // nobody at the old address
  ASSERT_TRUE(outcome.has_value());
  ASSERT_TRUE(outcome->record.has_value()) << "the true address was kept beside the liar's one";
  EXPECT_EQ(target_asks, (std::vector<std::string>{addr(0), addr(9)})) << "the most named first, before the liar's";
}

// A peer the walk first meets in one server's answer is that server's one name for it: the same answer naming it at a
// second address keeps no retry there, so a server that names a peer nobody answers for costs one ask a walk.
TEST(DhtLookupTest, APeerFirstNamedByAServerIsAskedOnceForItsNames) {
  const std::string target = Pid(7);
  const std::string server = Pid(20);
  const std::string named = Pid(30);
  const auto addr = [&](int i) { return "/ip4/10.9.9." + std::to_string(i) + "/udp/1/adp/2/p2p/" + named; };
  std::vector<std::string> named_asks;
  std::optional<DhtLookup::Outcome> outcome;
  DhtLookup::Run(
      target, {{server, DhtKeyOfPeerId(server), "/ip4/10.1.1.1/udp/1/adp/2/p2p/" + server}}, DhtLookup::Limits{},
      [&](const DhtLookupCandidate& asked, const DhtLookup::AnswerCb& answer) {
        if (asked.peer_key == server) {
          DhtLookupAnswer hints;
          hints.closer = {{named, addr(1)}, {named, addr(2)}};
          answer(std::move(hints));
          return;
        }
        named_asks.push_back(asked.hint_addr);
        answer(std::nullopt); // nobody there
      },
      {}, [&](DhtLookup::Outcome done) { outcome = std::move(done); });
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(named_asks, std::vector<std::string>{addr(1)}) << "its second name from the same server is not asked";
}

// A hint is judged by the peer and the address it names (RunSkippingAt): a peer held at one address is left out there
// and asked where another answer names it.
TEST(DhtLookupTest, AHintIsSkippedByThePeerAndTheAddressItNames) {
  const std::string target = Pid(7);
  const std::vector<std::string> servers{Pid(20), Pid(21)};
  const std::string held = Pid(30);
  const auto addr = [&](int i) { return "/ip4/10.9.9." + std::to_string(i) + "/udp/1/adp/2/p2p/" + held; };
  std::vector<std::string> held_asks;
  std::optional<DhtLookup::Outcome> outcome;
  std::vector<DhtLookupCandidate> seeds;
  for (const std::string& id : servers) {
    seeds.push_back({id, DhtKeyOfPeerId(id), "/ip4/10.1.1.1/udp/1/adp/2/p2p/" + id});
  }
  DhtLookup::RunSkippingAt(
      target, std::move(seeds), DhtLookup::Limits{},
      [&](const DhtLookupCandidate& asked, const DhtLookup::AnswerCb& answer) {
        if (asked.peer_key == held) {
          held_asks.push_back(asked.hint_addr);
          answer(DhtLookupAnswer{});
          return;
        }
        DhtLookupAnswer hints;
        hints.closer = {{held, addr(asked.peer_key == servers[0] ? 1 : 2)}};
        answer(std::move(hints));
      },
      [&](const std::string& peer_id, const std::string& address) { return peer_id == held && address == addr(1); },
      [&](DhtLookup::Outcome done) { outcome = std::move(done); });
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(held_asks, std::vector<std::string>{addr(2)}) << "left out where it is held, asked where it is not";
}

} // namespace
} // namespace pp::mesh
