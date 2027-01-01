// What the DHT does with the reach record's marks (docs/DHT.md § 4.2, Liveness): a query peer is never held down, an
// entry leaves the table at a failure in a row a minute after its first, and a mark holds its peer at the address it
// failed at only. And how an entry follows its peer when the peer links in from elsewhere (§ 4.2b).
// The host under test (A) runs a DhtClient over its own routing table, its liveness wired from a real reach record
// (WireDhtReach) that A's link events feed; every other node is a scripted DHT server on the same hub.
#include "mesh/dht/DhtKey.h"
#include "mesh/dht/DhtRecordCodec.h"
#include "mesh/dht/DhtRecordStore.h"
#include "mesh/dht/DhtRoutingTable.h"
#include "mesh/dht/client/DhtClient.h"
#include "mesh/reach/PeerReachRecord.h"
#include "mesh/reach/PeerReachSelect.h"
#include "mesh/testing/mesh_harness_support.h"

#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "amp/link/PeerId.h"
#include "common/ValueJson.h"
#include "crypto/MlDsa.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <ctime>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

using DhtFindRoe = DhtClient::FindPeerRoe;

/** An address outside every local range: a failure there counts once someone outside was heard. */
pp::adp::IpEndpoint OutsideAddress(const uint8_t net) {
  return pp::adp::IpEndpoint::V4(203, 0, net, 1, 1000);
}

/** One node on the hub: a stack, and (scripted) the DHT server it answers as. */
struct Node {
  pp::amp::MshIdentity identity;
  std::string peer_id;
  pp::adp::IpEndpoint addr;
  std::string ma;
  std::shared_ptr<pp::adp::MemoryDatagramIo> io;
  std::unique_ptr<pp::amp::AmpStack> stack;
  pp::amp::AmpRuntime* runtime = nullptr;
  /** Named in every find_peer answer. */
  std::vector<DhtCloserPeer> names;
  /** Records answered for their peer. */
  std::vector<PeerRoutingRecord> records;
  size_t find_peer_asks = 0;
  /** find_peer asks, by the PeerId asked for. */
  std::map<std::string, size_t> asked_for;
  size_t stores = 0;
  /** find_peer is counted and never answered. */
  bool silent = false;
  /** Every record is answered, whoever is asked for. */
  bool any_records = false;
  /** A ping is answered as a participant; false: as a host that takes no part in the DHT. */
  bool participant = true;
  std::vector<std::shared_ptr<pp::amp::ChannelSession>> sessions;
};

class MarksNet {
public:
  std::shared_ptr<pp::adp::VirtualClock> clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub = pp::adp::MemoryDatagramIo::MakeHub();
  std::vector<std::unique_ptr<Node>> nodes;
  Node* a = nullptr;
  PeerReachRecord record;
  std::unique_ptr<DhtRecordStore> store;
  std::unique_ptr<DhtFoundRecords> found;
  std::unique_ptr<DhtRoutingTable> table;
  std::unique_ptr<DhtClient> client;
  AmpDhtProtocolConfig config;
  /** A's failed dials, by peer, in order. */
  std::map<std::string, std::vector<pp::amp::LinkEvent>> failed;
  /** A's links up, in order. */
  std::vector<pp::amp::LinkEvent> connected;
  /** A's DHT hears each link event before the reach record takes it (as MeshHost builds them); false: after. */
  bool dht_hears_first = true;

  ~MarksNet() {
    if (client) {
      client->Stop();
    }
    for (auto& node : nodes) {
      if (node->runtime) {
        node->runtime->RemoveProtocolHandler(kDhtProtocolId);
      }
      node->sessions.clear();
    }
  }

  DhtClocks Clocks() const {
    return DhtClocks{.steady_ms = [clock = clock] { return clock->NowMs(); }};
  }
  int64_t Now() const { return clock->NowMs(); }

  /** A node with a fresh identity at `addr` (a node that moved reuses `same_as`'s identity). */
  Node* AddNode(const pp::adp::IpEndpoint& addr, const Node* same_as = nullptr,
                const std::function<void(pp::amp::PeerLinkConfig&)>& tune = {}) {
    auto node = std::make_unique<Node>();
    if (same_as) {
      node->identity = same_as->identity;
      node->peer_id = same_as->peer_id;
    } else {
      auto keys = crypto::MlDsa::GenerateKeyPair();
      EXPECT_TRUE(static_cast<bool>(keys));
      node->identity.ml_dsa_secret_key = std::move(keys->secret_key);
      node->identity.ml_dsa_public_key = std::move(keys->public_key);
      node->peer_id = test::DeriveTestPeerId(node->identity.ml_dsa_public_key).valueOr("");
    }
    node->addr = addr;
    node->ma = pp::amp::FormatAdpMultiaddr(addr, node->peer_id).valueOr("");
    node->io = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr);
    auto stack = test::MakeHarnessStack(node->io, clock, node->identity, node->peer_id, tune);
    EXPECT_TRUE(static_cast<bool>(stack));
    node->stack = std::move(*stack);
    node->runtime = &node->stack->Runtime();
    node->runtime->SetAcceptInbound(true);
    node->runtime->Start();
    nodes.push_back(std::move(node));
    return nodes.back().get();
  }

  /** A scripted DHT server: answers find_peer with its names and records, ping with a pong, as a participant. */
  Node* AddServer(const uint8_t net, const Node* same_as = nullptr) {
    Node* node = AddNode(OutsideAddress(net), same_as);
    Serve(*node);
    return node;
  }

  void Serve(Node& node) {
    node.runtime->SetProtocolHandler(kDhtProtocolId, [&node](pp::amp::LinkHandle, const std::string& remote,
                                                             const uint32_t channel_id) {
      auto holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
      *holder = node.runtime->BindChannel(
          remote, channel_id, pp::amp::ControlJsonChannelPolicy(), [&node, holder](Roe<std::vector<uint8_t>> frame) {
            if (!frame || !*holder) {
              return false;
            }
            const auto request = common::TryParseObject(std::string(frame->begin(), frame->end()));
            if (!request) {
              return false;
            }
            common::Object answer;
            answer.set("req_id", request->getString("req_id").value_or(""));
            answer.set("version", int64_t{kDhtWireVersion});
            answer.set("participant", node.participant);
            const std::string op = request->getString("op").value_or("");
            if (op == "ping") {
              answer.set("op", "pong");
              answer.set("peer_id", node.peer_id);
            } else if (op == "store") {
              ++node.stores;
              answer.set("op", "store_result");
              answer.set("ok", true);
            } else {
              ++node.find_peer_asks;
              const std::string target = request->getString("peer_id").value_or("");
              ++node.asked_for[target];
              if (node.silent) {
                return true;
              }
              answer.set("op", "find_peer_result");
              answer.set("peer_id", target);
              std::vector<common::Value> records;
              for (const PeerRoutingRecord& record : node.records) {
                if (record.peer_id == target || node.any_records) {
                  records.emplace_back(std::make_shared<common::Object>(PeerRoutingRecordToObject(record)));
                }
              }
              answer.set("records", common::makeArray(std::move(records)));
              answer.set("closer_peers", DhtCloserPeersToArray(node.names));
            }
            const std::string body = common::DumpJson(answer);
            (void)(*holder)->Send(std::vector<uint8_t>(body.begin(), body.end()));
            return true;
          });
      node.sessions.push_back(*holder);
    });
  }

  /** A, the host under test, with `query_peers`; its dials give up a silent address in two seconds. */
  void MakeA(const std::vector<Node*>& query_peers, const size_t k = DhtRoutingTable::kDefaultK) {
    a = AddNode(OutsideAddress(1), nullptr, [](pp::amp::PeerLinkConfig& c) {
      c.dial_timeout = std::chrono::milliseconds(2000);
      // Amp's dial backoff runs on the real clock: none here, where the walks run on the virtual one (a backoff of
      // zero ends as it is armed).
      c.dial_failure_backoff_initial = std::chrono::milliseconds(0);
      c.dial_failure_backoff = std::chrono::milliseconds(0);
    });
    const auto dht_hears = [this](const pp::amp::LinkEvent& event) {
      if (event.kind == pp::amp::LinkEvent::Kind::Connected) {
        connected.push_back(event);
      }
      if (client) {
        client->OnLinkEvent(event);
      }
    };
    // The reach record takes every failed dial as one made while someone outside was heard: the network worked.
    const auto record_takes = [this](const pp::amp::LinkEvent& event) {
      pp::amp::LinkEvent seen = event;
      if (seen.kind == pp::amp::LinkEvent::Kind::DialFailed) {
        seen.heard_outside = true;
        failed[seen.peer_id].push_back(seen);
      }
      record.OnLinkEvent(seen, Now(), /*network_gen=*/0);
    };
    if (dht_hears_first) {
      (void)a->runtime->AddLinkEventListener(dht_hears);
      (void)a->runtime->AddLinkEventListener(record_takes);
    } else {
      (void)a->runtime->AddLinkEventListener(record_takes);
      (void)a->runtime->AddLinkEventListener(dht_hears);
    }
    store = std::make_unique<DhtRecordStore>(Clocks());
    found = std::make_unique<DhtFoundRecords>(Clocks());
    table = std::make_unique<DhtRoutingTable>(a->peer_id, k);
    client = std::make_unique<DhtClient>(*a->runtime, *store, *found, *table, Clocks());
    config.local_peer_id = a->peer_id;
    config.listen_multiaddrs = {a->ma};
    config.device_signing_secret = a->identity.ml_dsa_secret_key;
    config.device_signing_public = a->identity.ml_dsa_public_key;
    config.participate = true;
    config.tunables.k_bucket_size = static_cast<int>(k);
    std::vector<std::string> keys;
    for (Node* q : query_peers) {
      keys.push_back(q->peer_id);
      EXPECT_TRUE(a->runtime->RegisterEndpoint(q->peer_id, q->ma).isOk()); // configured: proved
    }
    config.query_peer_keys = keys;
    WireDhtReach(
        config, [this](const std::string& peer_id) { return record.Facts(peer_id, 0); }, [this] { return Now(); });
    client->Configure(config);
    client->Start();
  }

  /** `peer` in A's table at `at`, an address A proved for it (it reached it there before). */
  void InTable(const Node& peer, const std::string& at) {
    ASSERT_TRUE(a->runtime->RegisterEndpoint(peer.peer_id, at).isOk());
    EXPECT_NE(client->NoteHeard(peer.peer_id, at), DhtRoutingTable::Heard::Rejected);
  }

  /** `peer` dials A from where it is: A's link in from it. */
  void LinkIn(Node& peer) {
    ASSERT_TRUE(peer.runtime->RegisterEndpoint(a->peer_id, a->ma).isOk());
    peer.runtime->EnsureAssociation(a->peer_id, [](pp::amp::LinkRoe) {});
    PumpUntil([&] { return a->runtime->IsConnected(peer.peer_id); }, 2000);
    ASSERT_TRUE(a->runtime->IsConnected(peer.peer_id));
  }

  /** `peer` drops its link to A. */
  void LinkOut(Node& peer) {
    (void)peer.runtime->RequestDropLink(a->peer_id);
    PumpUntil([&] { return !a->runtime->IsConnected(peer.peer_id); }, 2000);
    ASSERT_FALSE(a->runtime->IsConnected(peer.peer_id));
  }

  /** The record marks `peer` down at `at` (a failure taken there), `times` in a row. */
  void Mark(const std::string& peer, const std::string& at, const int times = 1) {
    for (int i = 0; i < times; ++i) {
      record.NoteFailed(peer, PeerReachFailure::NoAnswer, Now(), 0, {at});
    }
  }

  /**
   * One turn of every node, as a product's driver runs it (Drive): a dial a call started off the turn is swept for its
   * timeout like any other.
   */
  void PumpAll(const int64_t step_ms = 5) {
    clock->Advance(step_ms);
    for (auto& node : nodes) {
      (void)node->runtime->Drive();
    }
  }

  void PumpUntil(const std::function<bool()>& done, const int rounds = 8000) {
    for (int i = 0; i < rounds && !done(); ++i) {
      PumpAll();
    }
  }

  /** One walk of A's own (FindPeer of a target nobody holds a record for unless one is given), to its end. */
  DhtFindRoe Walk(const std::string& target) {
    std::optional<DhtFindRoe> result;
    a->runtime->IoExecutor()->RunAndWait( // on the io lane, as FindPeer is
        [&] { client->FindPeer(target, [&result](DhtFindRoe r) { result = std::move(r); }); });
    PumpUntil([&] { return result.has_value(); });
    EXPECT_TRUE(result.has_value()) << "the walk ended";
    PumpUntil([] { return false; }, 400); // asks still in flight settle
    return result.value_or(DhtFindRoe::error(DhtClient::Failure::Of(DhtClient::Err::Timeout, "unset")));
  }

  /** A target nobody is: a walk for it asks the closest it can find, and finds nothing. */
  static std::string Nobody(const int i) {
    return pp::amp::PeerIdFromIdentityKey(pp::amp::ByteVector(1952, static_cast<uint8_t>(i)));
  }

  /** A's dials to `peer` that failed, in order. */
  size_t FailedDials(const std::string& peer) const {
    const auto it = failed.find(peer);
    return it == failed.end() ? 0 : it->second.size();
  }
};

/** A signed record of `node` at `multiaddrs`, its key with it (checkable by anyone). */
PeerRoutingRecord SignedRecord(const Node& node, const std::vector<std::string>& multiaddrs, const int64_t seq = 1) {
  PeerRoutingRecord record;
  record.peer_id = node.peer_id;
  record.seq = seq;
  record.issued_at = static_cast<int64_t>(std::time(nullptr));
  record.multiaddrs = multiaddrs;
  auto signed_record = SignPeerRoutingRecord(record, node.identity.ml_dsa_secret_key);
  EXPECT_TRUE(static_cast<bool>(signed_record));
  signed_record->public_key_b64 = PeerRoutingPublicKeyB64(node.identity.ml_dsa_public_key).valueOr("");
  return *signed_record;
}

// An own outage: the uplink is gone for 30 s with no network change, so every dial fails, and the record takes each
// as if someone outside had been heard (the worst case). Each table entry fails once: passed over, never removed. The
// query peers fail again and again and are still asked: when the uplink is back, the next walk is answered at once,
// and the table is as it was.
TEST(ReachDhtMarksTest, AnOwnOutageLeavesTheTableAndTheQueryPeersAreStillAsked) {
  MarksNet net;
  Node* q = net.AddServer(2);
  std::vector<Node*> entries;
  for (uint8_t i = 0; i < 6; ++i) {
    entries.push_back(net.AddServer(static_cast<uint8_t>(10 + i)));
  }
  net.MakeA({q});
  for (Node* entry : entries) {
    net.InTable(*entry, entry->ma);
  }
  q->names = {{entries[0]->peer_id, entries[0]->ma}};
  ASSERT_TRUE(static_cast<bool>(net.Walk(MarksNet::Nobody(1))) == false); // nobody has it; everyone answers
  ASSERT_GT(q->find_peer_asks, 0u);
  const size_t table_before = net.table->Size();
  ASSERT_EQ(table_before, entries.size() + 1)
      << "and the query peer: it answered as a participant where it was dialled";
  ASSERT_TRUE(net.table->Contains(q->peer_id));

  // The uplink goes: every link ends, and nothing A sends arrives.
  for (auto& node : net.nodes) {
    if (node.get() != net.a) {
      (void)net.a->runtime->RequestDropLink(node->peer_id);
    }
  }
  net.PumpUntil([&] { return !net.a->runtime->IsConnected(q->peer_id); }, 400);
  net.a->io->SetDropRate(1.0);
  const size_t q_failed_before = net.FailedDials(q->peer_id);
  const int64_t outage_end = net.Now() + 30'000;
  int target = 100;
  while (net.Now() < outage_end) {
    (void)net.Walk(MarksNet::Nobody(target++));
    net.client->SweepHeldDown();
  }
  EXPECT_GE(net.FailedDials(q->peer_id) - q_failed_before, 2u) << "the query peer was asked through the outage";
  EXPECT_GE(net.record.Facts(q->peer_id, 0).fails_in_row, 2) << "and the record holds it down";
  for (Node* entry : entries) {
    const PeerReachFacts facts = net.record.Facts(entry->peer_id, 0);
    EXPECT_EQ(facts.fails_in_row, 1) << "each entry was dialled once, then passed over";
    EXPECT_TRUE(net.table->Contains(entry->peer_id)) << "one failure passes an entry over: it stays";
  }
  EXPECT_EQ(net.client->OutboundStats().reach_gone_removed, 0u);
  EXPECT_GT(net.client->OutboundStats().reach_marks_acted_on, 0u) << "held-down entries were passed over";

  // The uplink is back: the query peer, held down in the record, is asked and answers.
  net.a->io->SetDropRate(0.0);
  const size_t q_asks = q->find_peer_asks;
  (void)net.Walk(MarksNet::Nobody(target++));
  EXPECT_GT(q->find_peer_asks, q_asks) << "the query peer brought the host back";
  net.client->SweepHeldDown();
  EXPECT_EQ(net.table->Size(), table_before) << "the table is as it was";
}

// SweepHeldDown keeps an entry after one failure, and after a second one second later (one reach's redial); it removes
// it at a failure in a row a minute after the first.
TEST(ReachDhtMarksTest, TheSweepRemovesAnEntryAtItsSecondFailureInARow) {
  MarksNet net;
  Node* q = net.AddServer(2);
  Node* x = net.AddServer(20);
  net.MakeA({q});
  net.InTable(*x, x->ma);
  net.Mark(x->peer_id, x->ma);
  net.client->SweepHeldDown();
  EXPECT_TRUE(net.table->Contains(x->peer_id)) << "held down once: passed over, kept";
  net.clock->Advance(1000);
  net.Mark(x->peer_id, x->ma);
  ASSERT_EQ(net.record.Facts(x->peer_id, 0).fails_in_row, 2);
  net.client->SweepHeldDown();
  EXPECT_TRUE(net.table->Contains(x->peer_id)) << "two failures a second apart: kept";
  EXPECT_EQ(net.client->OutboundStats().reach_gone_removed, 0u);
  net.clock->Advance(kReachGoneSpanMs - 1000);
  net.Mark(x->peer_id, x->ma);
  net.client->SweepHeldDown();
  EXPECT_FALSE(net.table->Contains(x->peer_id)) << "a failure in a row a minute after the first: gone";
  EXPECT_EQ(net.client->OutboundStats().reach_gone_removed, 1u);
}

// Two failures a minute apart, with nothing between them: the sweep removes the entry.
TEST(ReachDhtMarksTest, TheSweepRemovesAnEntryFailedTwiceAMinuteApart) {
  MarksNet net;
  Node* q = net.AddServer(2);
  Node* x = net.AddServer(20);
  net.MakeA({q});
  net.InTable(*x, x->ma);
  net.Mark(x->peer_id, x->ma);
  net.clock->Advance(kReachGoneSpanMs);
  net.Mark(x->peer_id, x->ma);
  net.client->SweepHeldDown();
  EXPECT_FALSE(net.table->Contains(x->peer_id)) << "gone";
  EXPECT_EQ(net.client->OutboundStats().reach_gone_removed, 1u);
}

// A full bucket's oldest, due a ping (quiet for 15 min) when a newcomer is heard: held down once, it is passed over
// (not pinged, it stays, the newcomer waits as a replacement), and again after a second failure a second later; gone (a
// failure in a row a minute after the first), it leaves and the newcomer moves in.
TEST(ReachDhtMarksTest, AFullBucketsOldestHeldDownOnceStaysAndLeavesWhenGone) {
  MarksNet net;
  Node* q = net.AddServer(2);
  net.MakeA({q}, /*k=*/1);
  // Two peers in one bucket of A's table: with k = 1, the second finds it full.
  std::vector<Node*> peers;
  std::map<int, Node*> by_bucket;
  Node* oldest = nullptr;
  Node* newcomer = nullptr;
  for (uint8_t i = 0; i < 40 && !newcomer; ++i) {
    Node* node = net.AddServer(static_cast<uint8_t>(30 + i));
    const int bucket = DhtBucketIndex(net.table->SelfKey(), *DhtKeyOfPeerId(node->peer_id));
    if (const auto it = by_bucket.find(bucket); it != by_bucket.end()) {
      oldest = it->second;
      newcomer = node;
    } else {
      by_bucket[bucket] = node;
    }
  }
  ASSERT_NE(newcomer, nullptr);
  net.InTable(*oldest, oldest->ma);
  net.clock->Advance(DhtClient::kQuietBeforePingMs + 1000);
  net.Mark(oldest->peer_id, oldest->ma);
  const size_t oldest_asks = oldest->find_peer_asks;
  EXPECT_EQ(net.client->NoteHeard(newcomer->peer_id, newcomer->ma), DhtRoutingTable::Heard::Pending);
  net.PumpUntil([] { return false; }, 400);
  EXPECT_TRUE(net.table->Contains(oldest->peer_id)) << "held down once: passed over, it stays";
  EXPECT_FALSE(net.table->Contains(newcomer->peer_id)) << "the newcomer waits as a replacement";
  EXPECT_EQ(net.FailedDials(oldest->peer_id), 0u) << "not pinged";
  EXPECT_EQ(oldest->find_peer_asks, oldest_asks);
  EXPECT_EQ(net.client->OutboundStats().reach_marks_acted_on, 1u) << "passed over: once a mark";

  net.clock->Advance(1000);
  net.Mark(oldest->peer_id, oldest->ma);
  ASSERT_EQ(net.record.Facts(oldest->peer_id, 0).fails_in_row, 2);
  EXPECT_EQ(net.client->NoteHeard(newcomer->peer_id, newcomer->ma), DhtRoutingTable::Heard::Pending);
  EXPECT_TRUE(net.table->Contains(oldest->peer_id)) << "two failures seconds apart: passed over, it stays";
  EXPECT_FALSE(net.table->Contains(newcomer->peer_id));
  EXPECT_EQ(net.FailedDials(oldest->peer_id), 0u) << "not pinged";

  net.clock->Advance(kReachGoneSpanMs);
  net.Mark(oldest->peer_id, oldest->ma);
  EXPECT_EQ(net.client->NoteHeard(newcomer->peer_id, newcomer->ma), DhtRoutingTable::Heard::Pending);
  EXPECT_FALSE(net.table->Contains(oldest->peer_id)) << "gone: it leaves";
  EXPECT_TRUE(net.table->Contains(newcomer->peer_id)) << "and the newcomer moves in";
  EXPECT_EQ(net.client->OutboundStats().reach_gone_removed, 1u);
}

// A table entry held down at the address it holds is not asked there: no dial goes to it.
TEST(ReachDhtMarksTest, ATableSeedHeldDownAtItsAddressIsPassedOver) {
  MarksNet net;
  Node* q = net.AddServer(2);
  Node* x = net.AddServer(20);
  net.MakeA({q});
  net.InTable(*x, x->ma);
  net.Mark(x->peer_id, x->ma);
  (void)net.Walk(MarksNet::Nobody(1));
  (void)net.Walk(MarksNet::Nobody(2));
  EXPECT_EQ(x->find_peer_asks, 0u) << "passed over";
  EXPECT_EQ(net.FailedDials(x->peer_id), 0u);
  EXPECT_FALSE(net.a->runtime->IsConnected(x->peer_id)) << "never dialled";
  EXPECT_GT(q->find_peer_asks, 0u);
  EXPECT_EQ(net.client->OutboundStats().reach_marks_acted_on, 1u) << "logged once for the mark, not each walk";
  EXPECT_TRUE(net.table->Contains(x->peer_id));
}

// X moved: asked at E, its old address, it is silent there (proved, so held down, failed at E); H names it at E2. It
// is asked at E2 in that walk (dialled there alone, unproven), and in the next. While E2 is silent too, the record
// takes nothing from those dials; once X answers at E2 it is Live.
TEST(ReachDhtMarksTest, AMovedPeerHeldDownAtItsOldAddressIsAskedWhereAHintNamesIt) {
  MarksNet net;
  Node* q = net.AddServer(2);
  Node* h = net.AddServer(3);
  Node* x_old = net.AddNode(OutsideAddress(20)); // nobody answers there once X has moved
  net.MakeA({q});
  const std::string e = x_old->ma;
  x_old->io->SetDropRate(1.0);
  net.InTable(*x_old, e);
  q->names = {{h->peer_id, h->ma}};
  const pp::adp::IpEndpoint e2_addr = OutsideAddress(21);
  const std::string e2 = pp::amp::FormatAdpMultiaddr(e2_addr, x_old->peer_id).valueOr("");
  h->names = {{x_old->peer_id, e2}};

  (void)net.Walk(MarksNet::Nobody(1));
  PeerReachFacts facts = net.record.Facts(x_old->peer_id, 0);
  ASSERT_EQ(facts.state, PeerReachState::Down) << "silent at E, a proved address";
  EXPECT_EQ(facts.fails_in_row, 1);
  EXPECT_EQ(facts.failed_at, std::vector<std::string>{e});
  ASSERT_EQ(net.FailedDials(x_old->peer_id), 2u) << "asked at E, then at E2 in the same walk";
  const pp::amp::LinkEvent& at_e2 = net.failed[x_old->peer_id][1];
  EXPECT_TRUE(at_e2.proved_addresses_tried.empty()) << "E2 alone, unproven: E was not tried again";
  EXPECT_EQ(net.client->OutboundStats().reach_held_asked_elsewhere, 1u);
  EXPECT_EQ(net.a->runtime->PreferredMultiaddr(x_old->peer_id).value_or(""), e) << "the dial book put back";

  (void)net.Walk(MarksNet::Nobody(2));
  facts = net.record.Facts(x_old->peer_id, 0);
  EXPECT_EQ(net.FailedDials(x_old->peer_id), 3u) << "the next walk asked it at E2 once, and not at E";
  EXPECT_TRUE(net.failed[x_old->peer_id][2].proved_addresses_tried.empty());
  EXPECT_EQ(facts.fails_in_row, 1) << "the record took nothing from E2";
  EXPECT_EQ(facts.failed_at, std::vector<std::string>{e});
  EXPECT_TRUE(net.table->Contains(x_old->peer_id));

  // X comes up at E2: the next walk asks it there, and the record holds it Live.
  Node* x = net.AddNode(e2_addr, x_old);
  net.Serve(*x);
  (void)net.Walk(MarksNet::Nobody(3));
  EXPECT_EQ(x->find_peer_asks, 1u) << "asked at E2";
  EXPECT_EQ(net.record.Facts(x->peer_id, 0).state, PeerReachState::Live);
  EXPECT_EQ(net.table->Find(x->peer_id)->multiaddr, e2) << "its answer moves the entry (NoteHeard)";
}

// A peer the dial book holds only an address booked behind for (appended, v16.37) has no address of its own: a hint's
// address is dialled first, as for a peer with none, and the booked one is not.
TEST(ReachDhtMarksTest, APeerBookedAloneIsAskedWhereAHintNamesIt) {
  MarksNet net;
  Node* q = net.AddServer(2);
  Node* x = net.AddServer(20);
  net.MakeA({q});
  const std::string booked = pp::amp::FormatAdpMultiaddr(OutsideAddress(21), x->peer_id).valueOr(""); // nobody
  ASSERT_TRUE(net.a->runtime->AppendEndpoint(x->peer_id, booked).valueOr(false));
  q->names = {{x->peer_id, x->ma}};
  (void)net.Walk(MarksNet::Nobody(1));
  EXPECT_GT(x->find_peer_asks, 0u) << "asked at the hint's address";
  EXPECT_EQ(net.FailedDials(x->peer_id), 0u) << "not dialled at the booked address";
}

// A held-down peer asked elsewhere gets back what the book held as its own, and never an address booked behind: X,
// held down at E and booked alone at B, is asked at E2 (nobody there); its book is put back at E, not B.
TEST(ReachDhtMarksTest, AHeldDownPeerAskedElsewhereGetsNoBookedAddressBack) {
  MarksNet net;
  Node* q = net.AddServer(2);
  Node* x = net.AddNode(OutsideAddress(20));
  x->io->SetDropRate(1.0);
  net.MakeA({q});
  const std::string e = x->ma;
  const std::string e2 = pp::amp::FormatAdpMultiaddr(OutsideAddress(21), x->peer_id).valueOr("");
  const std::string b = pp::amp::FormatAdpMultiaddr(OutsideAddress(22), x->peer_id).valueOr("");
  ASSERT_TRUE(net.a->runtime->AppendEndpoint(x->peer_id, b).valueOr(false));
  net.Mark(x->peer_id, e);
  q->names = {{x->peer_id, e2}};
  (void)net.Walk(MarksNet::Nobody(1));
  ASSERT_EQ(net.client->OutboundStats().reach_held_asked_elsewhere, 1u) << "asked at E2";
  EXPECT_EQ(net.a->runtime->HeldMultiaddr(x->peer_id), e) << "put back: E, where it is held down";
}

// A full bucket's oldest entry the dial book holds only an address booked behind for: the ping registers the entry's
// own address, unproven, and asks it there, not at the booked one; it answers and stays.
TEST(ReachDhtMarksTest, AFullBucketsOldestBookedAloneIsPingedAtItsEntrysAddress) {
  MarksNet net;
  Node* q = net.AddServer(2);
  net.MakeA({q}, /*k=*/1);
  std::map<int, Node*> by_bucket;
  Node* oldest = nullptr;
  Node* newcomer = nullptr;
  for (uint8_t i = 0; i < 40 && !newcomer; ++i) {
    Node* node = net.AddServer(static_cast<uint8_t>(30 + i));
    const int bucket = DhtBucketIndex(net.table->SelfKey(), *DhtKeyOfPeerId(node->peer_id));
    if (const auto it = by_bucket.find(bucket); it != by_bucket.end()) {
      oldest = it->second;
      newcomer = node;
    } else {
      by_bucket[bucket] = node;
    }
  }
  ASSERT_NE(newcomer, nullptr);
  ASSERT_NE(net.client->NoteHeard(oldest->peer_id, oldest->ma), DhtRoutingTable::Heard::Rejected);
  const std::string booked = pp::amp::FormatAdpMultiaddr(OutsideAddress(200), oldest->peer_id).valueOr(""); // nobody
  ASSERT_TRUE(net.a->runtime->AppendEndpoint(oldest->peer_id, booked).valueOr(false));
  net.clock->Advance(DhtClient::kQuietBeforePingMs + 1000);
  EXPECT_EQ(net.client->NoteHeard(newcomer->peer_id, newcomer->ma), DhtRoutingTable::Heard::Pending);
  net.PumpUntil([] { return false; }, 1000);
  EXPECT_EQ(net.FailedDials(oldest->peer_id), 0u) << "not dialled at the booked address";
  EXPECT_TRUE(net.table->Contains(oldest->peer_id)) << "it answered: it stays";
  EXPECT_FALSE(net.table->Contains(newcomer->peer_id));
}

// A candidate the dial book holds only an address booked behind for is pinged at the address its hint named, as one
// with none: it answers, and moves into the table.
TEST(ReachDhtMarksTest, ACandidateBookedAloneIsPingedAtItsHintsAddress) {
  MarksNet net;
  Node* q = net.AddServer(2);
  Node* x = net.AddServer(20);
  net.MakeA({q});
  const std::string booked = pp::amp::FormatAdpMultiaddr(OutsideAddress(21), x->peer_id).valueOr(""); // nobody
  ASSERT_TRUE(net.a->runtime->AppendEndpoint(x->peer_id, booked).valueOr(false));
  ASSERT_EQ(net.table->NoteCandidate(x->peer_id, x->ma, q->peer_id, net.Now()), DhtRoutingTable::Noted::Added);
  net.client->PingCandidatesIfDue();
  net.PumpUntil([&] { return net.table->Contains(x->peer_id); }, 1000);
  EXPECT_TRUE(net.table->Contains(x->peer_id)) << "pinged at the hint's address: it answered";
  EXPECT_EQ(net.FailedDials(x->peer_id), 0u);
}

// A peer booked alone, asked at a hint's address where nobody answers: the walk's undo forgets what it registered and
// leaves the booked address, dialled next (Amp v10.4; docs/PEER_REACH.md § 4.2c).
TEST(ReachDhtMarksTest, AnAskAtADeadHintLeavesTheBookedAddress) {
  MarksNet net;
  Node* q = net.AddServer(2);
  Node* x = net.AddServer(20);
  net.MakeA({q});
  const std::string booked = pp::amp::FormatAdpMultiaddr(OutsideAddress(21), x->peer_id).valueOr(""); // nobody
  const std::string dead = pp::amp::FormatAdpMultiaddr(OutsideAddress(23), x->peer_id).valueOr("");   // nobody
  ASSERT_TRUE(net.a->runtime->AppendEndpoint(x->peer_id, booked).valueOr(false));
  q->names = {{x->peer_id, dead}};
  (void)net.Walk(MarksNet::Nobody(1));
  net.PumpUntil([] { return false; }, 2000);
  EXPECT_EQ(net.a->runtime->PreferredMultiaddr(x->peer_id).value_or("<none>"), booked);
  EXPECT_TRUE(net.a->runtime->RemoveEndpoint(x->peer_id, booked)) << "still its booking's to take back";
}

// A candidate booked alone, pinged at a hint's address where nobody answers: the ping's undo leaves the booked address.
TEST(ReachDhtMarksTest, ACandidatePingedAtADeadHintLeavesTheBookedAddress) {
  MarksNet net;
  Node* q = net.AddServer(2);
  Node* x = net.AddServer(20);
  net.MakeA({q});
  const std::string booked = pp::amp::FormatAdpMultiaddr(OutsideAddress(21), x->peer_id).valueOr(""); // nobody
  const std::string dead = pp::amp::FormatAdpMultiaddr(OutsideAddress(23), x->peer_id).valueOr("");   // nobody
  ASSERT_TRUE(net.a->runtime->AppendEndpoint(x->peer_id, booked).valueOr(false));
  ASSERT_EQ(net.table->NoteCandidate(x->peer_id, dead, q->peer_id, net.Now()), DhtRoutingTable::Noted::Added);
  net.client->PingCandidatesIfDue();
  net.PumpUntil([] { return false; }, 5000);
  EXPECT_FALSE(net.table->Contains(x->peer_id)) << "nobody answered there";
  EXPECT_EQ(net.a->runtime->PreferredMultiaddr(x->peer_id).value_or("<none>"), booked);
  EXPECT_TRUE(net.a->runtime->RemoveEndpoint(x->peer_id, booked)) << "still its booking's to take back";
}

// A candidate whose hint names the very address booked for it, pinged where nobody answers: the ping registers the
// address and its undo forgets it, and the booking holds it through both, booked before the ping or while it is out
// (Amp v10.4; docs/PEER_REACH.md § 4.2c).
TEST(ReachDhtMarksTest, ACandidatePingedAtItsBookedAddressWhereNobodyAnswersLeavesTheBooking) {
  for (const bool booked_first : {true, false}) {
    MarksNet net;
    Node* q = net.AddServer(2);
    Node* x = net.AddServer(20);
    net.MakeA({q});
    const std::string booked = pp::amp::FormatAdpMultiaddr(OutsideAddress(21), x->peer_id).valueOr(""); // nobody
    if (booked_first) {
      ASSERT_TRUE(net.a->runtime->AppendEndpoint(x->peer_id, booked).valueOr(false));
    }
    ASSERT_EQ(net.table->NoteCandidate(x->peer_id, booked, q->peer_id, net.Now()), DhtRoutingTable::Noted::Added);
    net.client->PingCandidatesIfDue();
    if (!booked_first) {
      ASSERT_EQ(net.a->runtime->HeldMultiaddr(x->peer_id).value_or("<none>"), booked) << "the ping registered it";
      ASSERT_TRUE(net.a->runtime->AppendEndpoint(x->peer_id, booked).valueOr(false)) << "held where it stands";
    }
    net.PumpUntil([] { return false; }, 5000);
    EXPECT_FALSE(net.table->Contains(x->peer_id)) << booked_first << ": nobody answered there";
    EXPECT_EQ(net.a->runtime->PreferredMultiaddr(x->peer_id).value_or("<none>"), booked) << booked_first;
    EXPECT_EQ(net.a->runtime->HeldMultiaddr(x->peer_id), std::nullopt) << booked_first << ": the ping's went";
    EXPECT_TRUE(net.a->runtime->RemoveEndpoint(x->peer_id, booked)) << booked_first << ": its booking's to end";
    EXPECT_EQ(net.a->runtime->PreferredMultiaddr(x->peer_id), std::nullopt) << booked_first;
  }
}

// The same where the peer answers at its booked address but takes no part in the DHT, so the table does not take it
// in: the ping's undo forgets what it registered, and the booking holds the address.
TEST(ReachDhtMarksTest, ACandidateThatAnswersAtItsBookedAddressButIsNotTakenInLeavesTheBooking) {
  for (const bool booked_first : {true, false}) {
    MarksNet net;
    Node* q = net.AddServer(2);
    Node* x = net.AddServer(20);
    x->participant = false;
    net.MakeA({q});
    const std::string booked = x->ma;
    if (booked_first) {
      ASSERT_TRUE(net.a->runtime->AppendEndpoint(x->peer_id, booked).valueOr(false));
    }
    ASSERT_EQ(net.table->NoteCandidate(x->peer_id, booked, q->peer_id, net.Now()), DhtRoutingTable::Noted::Added);
    net.client->PingCandidatesIfDue();
    if (!booked_first) {
      ASSERT_EQ(net.a->runtime->HeldMultiaddr(x->peer_id).value_or("<none>"), booked) << "the ping registered it";
      ASSERT_TRUE(net.a->runtime->AppendEndpoint(x->peer_id, booked).valueOr(false)) << "held where it stands";
    }
    net.PumpUntil([] { return false; }, 2000);
    EXPECT_FALSE(net.table->Contains(x->peer_id)) << booked_first << ": no part in the DHT";
    EXPECT_EQ(net.FailedDials(x->peer_id), 0u) << booked_first << ": it answered";
    EXPECT_EQ(net.a->runtime->PreferredMultiaddr(x->peer_id).value_or("<none>"), booked) << booked_first;
    EXPECT_EQ(net.a->runtime->HeldMultiaddr(x->peer_id), std::nullopt) << booked_first << ": the ping's went";
    EXPECT_TRUE(net.a->runtime->RemoveEndpoint(x->peer_id, booked)) << booked_first << ": its booking's to end";
  }
}

// The same for a record A holds: a signed record naming the held-down entry elsewhere seeds it there.
TEST(ReachDhtMarksTest, AHeldRecordNamingAHeldDownEntryElsewhereSeedsItThere) {
  MarksNet net;
  Node* q = net.AddServer(2);
  Node* x_old = net.AddNode(OutsideAddress(20));
  net.MakeA({q});
  net.InTable(*x_old, x_old->ma);
  net.Mark(x_old->peer_id, x_old->ma);
  Node* x = net.AddNode(OutsideAddress(21), x_old);
  net.Serve(*x);
  net.found->Put(DhtFoundRecords::kSelf, SignedRecord(*x, {x->ma}, 2));
  (void)net.Walk(MarksNet::Nobody(1));
  EXPECT_EQ(x->find_peer_asks, 1u) << "asked where its record names it";
  EXPECT_EQ(net.record.Facts(x->peer_id, 0).state, PeerReachState::Live);
  EXPECT_EQ(net.table->Find(x->peer_id)->multiaddr, x->ma) << "its answer moves the entry (NoteHeard)";
}

// A liar names a held-down X at made-up addresses, two in each answer, in each of N walks: each costs at most one dial
// to X a walk (one server names a peer at one address a walk), and the record takes nothing from them.
TEST(ReachDhtMarksTest, ALiarNamingAHeldDownPeerBuysOneDialAWalk) {
  MarksNet net;
  Node* q = net.AddServer(2);
  Node* liar = net.AddServer(3);
  Node* x = net.AddServer(20);
  net.MakeA({q});
  net.InTable(*x, x->ma);
  net.Mark(x->peer_id, x->ma);
  q->names = {{liar->peer_id, liar->ma}};
  constexpr int kWalks = 4;
  for (int walk = 0; walk < kWalks; ++walk) {
    const auto fake = [&](const uint8_t n) {
      return pp::amp::FormatAdpMultiaddr(OutsideAddress(static_cast<uint8_t>(100 + 2 * walk + n)), x->peer_id)
          .valueOr("");
    };
    liar->names = {{x->peer_id, fake(0)}, {x->peer_id, fake(1)}};
    const size_t before = net.FailedDials(x->peer_id);
    (void)net.Walk(MarksNet::Nobody(walk + 1));
    EXPECT_LE(net.FailedDials(x->peer_id) - before, 1u) << "walk " << walk;
  }
  EXPECT_EQ(x->find_peer_asks, 0u) << "X itself was never reached: its address is held";
  for (const pp::amp::LinkEvent& event : net.failed[x->peer_id]) {
    EXPECT_TRUE(event.proved_addresses_tried.empty()) << "only the made-up address, unproven";
  }
  const PeerReachFacts facts = net.record.Facts(x->peer_id, 0);
  EXPECT_EQ(facts.fails_in_row, 1) << "the record is untouched";
  EXPECT_EQ(facts.failed_at, std::vector<std::string>{x->ma});
  EXPECT_TRUE(net.table->Contains(x->peer_id));
}

// One bucket whose every entry moved once (each held down at its old address) while candidates wait in it: the entries
// stay through sweeps and the candidates' turn, and walks still find a record the moved entries hold, asking each where
// a hint names it now.
TEST(ReachDhtMarksTest, ABucketWhoseEveryEntryMovedOnceStaysAndWalksStillFindTargets) {
  MarksNet net;
  Node* q = net.AddServer(2);
  net.MakeA({q}, /*k=*/3);
  // Three peers of one bucket, and two more of it for candidates.
  std::map<int, std::vector<Node*>> by_bucket;
  std::vector<Node*>* bucket = nullptr;
  for (uint8_t i = 0; i < 60 && !bucket; ++i) {
    Node* node = net.AddNode(OutsideAddress(static_cast<uint8_t>(30 + i)));
    std::vector<Node*>& same = by_bucket[DhtBucketIndex(net.table->SelfKey(), *DhtKeyOfPeerId(node->peer_id))];
    same.push_back(node);
    if (same.size() == 5) {
      bucket = &same;
    }
  }
  ASSERT_NE(bucket, nullptr);
  // The target, and the bucket in its order: the three closest to it are the entries, the walk's k closest (Q, not in
  // the bucket, farther), and the other two the candidates.
  Node target;
  const DhtKey q_key = *DhtKeyOfPeerId(q->peer_id);
  for (int tries = 0; tries < 200 && target.peer_id.empty(); ++tries) {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    ASSERT_TRUE(static_cast<bool>(keys));
    const std::string peer_id = test::DeriveTestPeerId(keys->public_key).valueOr("");
    const DhtKey key = *DhtKeyOfPeerId(peer_id);
    std::sort(bucket->begin(), bucket->end(), [&](const Node* x, const Node* y) {
      return DhtCloser(key, *DhtKeyOfPeerId(x->peer_id), *DhtKeyOfPeerId(y->peer_id));
    });
    if (DhtCloser(key, *DhtKeyOfPeerId((*bucket)[2]->peer_id), q_key)) {
      target.identity.ml_dsa_secret_key = std::move(keys->secret_key);
      target.identity.ml_dsa_public_key = std::move(keys->public_key);
      target.peer_id = peer_id;
    }
  }
  ASSERT_FALSE(target.peer_id.empty());
  target.ma = pp::amp::FormatAdpMultiaddr(OutsideAddress(200), target.peer_id).valueOr("");
  const PeerRoutingRecord target_record = SignedRecord(target, {target.ma});
  std::vector<Node*> moved; // each entry, now at its new address
  for (size_t i = 0; i < 3; ++i) {
    Node* old_at = (*bucket)[i];
    old_at->io->SetDropRate(1.0);
    net.InTable(*old_at, old_at->ma);
    net.Mark(old_at->peer_id, old_at->ma);
    Node* now_at = net.AddServer(static_cast<uint8_t>(150 + i), old_at);
    now_at->records = {target_record};
    moved.push_back(now_at);
  }
  for (size_t i = 3; i < 5; ++i) { // named by Q: candidates in the same bucket
    net.Serve(*(*bucket)[i]);
    q->names.push_back({(*bucket)[i]->peer_id, (*bucket)[i]->ma});
  }
  for (Node* m : moved) {
    q->names.push_back({m->peer_id, m->ma});
  }

  const auto sweep_and_check = [&](const char* when) {
    for (int round = 0; round < 3; ++round) {
      net.client->SweepHeldDown();
      net.client->PingCandidatesIfDue();
      net.PumpUntil([] { return false; }, 400);
    }
    for (size_t i = 0; i < 3; ++i) {
      EXPECT_TRUE(net.table->Contains(moved[i]->peer_id)) << "entry " << i << " stays " << when;
    }
  };
  sweep_and_check("before the walk");
  const DhtFindRoe walked = net.Walk(target.peer_id);
  ASSERT_TRUE(static_cast<bool>(walked)) << "found through the moved entries";
  EXPECT_EQ(walked->record.peer_id, target.peer_id);
  sweep_and_check("after the walk");
  size_t asked = 0;
  for (Node* m : moved) {
    asked += m->find_peer_asks;
  }
  EXPECT_GT(asked, 0u) << "asked at their new addresses";
}

// Within one walk, a held-down peer's ask at another address is one dial at that address: the record counts the walk's
// failures at most once a peer, however many addresses the walk tries for it (the dial a failure is counted by).
TEST(ReachDhtMarksTest, OneWalkCountsAPeersFailureOnce) {
  MarksNet net;
  Node* q = net.AddServer(2);
  Node* h = net.AddServer(3);
  Node* x = net.AddNode(OutsideAddress(20));
  net.MakeA({q});
  x->io->SetDropRate(1.0);
  net.InTable(*x, x->ma);
  q->names = {{h->peer_id, h->ma}};
  h->names = {{x->peer_id, pp::amp::FormatAdpMultiaddr(OutsideAddress(21), x->peer_id).valueOr("")}};
  (void)net.Walk(MarksNet::Nobody(1));
  EXPECT_EQ(net.FailedDials(x->peer_id), 2u) << "at its table address, then where H named it";
  EXPECT_EQ(net.record.Facts(x->peer_id, 0).fails_in_row, 1) << "one failure taken for the walk";
  EXPECT_TRUE(net.table->Contains(x->peer_id));
  net.client->SweepHeldDown();
  EXPECT_TRUE(net.table->Contains(x->peer_id)) << "not gone";
}

// A server names a held-down X at the address its mark holds, spelled another way (the port with a leading zero): the
// same address, so X is passed over there as at its own spelling, and not dialled.
TEST(ReachDhtMarksTest, AHeldDownPeerNamedAtItsHeldAddressSpelledAnotherWayIsPassedOver) {
  MarksNet net;
  Node* q = net.AddServer(2);
  Node* x = net.AddServer(20);
  net.MakeA({q});
  net.InTable(*x, x->ma);
  net.Mark(x->peer_id, x->ma);
  std::string respelled = x->ma;
  const size_t port_at = respelled.find("/udp/1000/");
  ASSERT_NE(port_at, std::string::npos);
  respelled.replace(port_at, 10, "/udp/01000/");
  ASSERT_TRUE(static_cast<bool>(pp::amp::ParseAdpMultiaddr(respelled))) << respelled;
  q->names = {{x->peer_id, respelled}};
  (void)net.Walk(MarksNet::Nobody(1));
  EXPECT_EQ(x->find_peer_asks, 0u) << "passed over at its held address, however it is spelled";
  EXPECT_FALSE(net.a->runtime->IsConnected(x->peer_id));
  EXPECT_EQ(net.client->OutboundStats().reach_held_asked_elsewhere, 0u);
}

// A query peer the record holds down (it failed once, and is silent through the publish) is still stored at: the
// publish's walk asks it, and the store goes to it too.
TEST(ReachDhtMarksTest, AQueryPeerHeldDownIsStillAStoreTarget) {
  MarksNet net;
  Node* q = net.AddNode(OutsideAddress(2));
  Node* h = net.AddServer(3);
  net.MakeA({q, h});
  // Their records held: the warm-up asks for neither, so the publish alone dials Q.
  net.found->Put(DhtFoundRecords::kSelf, SignedRecord(*q, {q->ma}));
  net.found->Put(DhtFoundRecords::kSelf, SignedRecord(*h, {h->ma}));
  q->io->SetDropRate(1.0);
  net.Mark(q->peer_id, q->ma);
  ASSERT_EQ(net.record.Facts(q->peer_id, 0).state, PeerReachState::Down);
  net.client->PublishSelfIfDue();
  net.PumpUntil([&] { return net.client->OutboundStats().self_publishes > 0; });
  ASSERT_EQ(net.client->OutboundStats().self_publishes, 1u);
  const size_t walk_dials = net.FailedDials(q->peer_id);
  EXPECT_EQ(walk_dials, 1u) << "the publish's walk asked Q";
  net.PumpUntil([] { return false; }, 600); // the store's dial times out
  EXPECT_EQ(net.FailedDials(q->peer_id), walk_dials + 1) << "and the store went to Q";
  EXPECT_EQ(h->stores, 1u) << "as to H";
}

// A query peer the record holds down, whose own record this host does not hold, is still looked up by the warm-up.
TEST(ReachDhtMarksTest, AQueryPeerHeldDownIsStillWarmedUp) {
  MarksNet net;
  Node* q = net.AddServer(2);
  net.MakeA({q});
  net.Mark(q->peer_id, q->ma);
  ASSERT_EQ(net.record.Facts(q->peer_id, 0).state, PeerReachState::Down);
  net.client->PublishSelfIfDue(); // the warm-up runs first
  net.PumpUntil([&] { return q->asked_for[q->peer_id] > 0; }, 2000);
  EXPECT_GT(q->asked_for[q->peer_id], 0u) << "Q's own record was looked for";
}

// A helped walk passes a held-down peer over wherever it is named, but a query peer is never held down: Q, silent at
// the address it failed at, is asked where H names it now, and answers there.
TEST(ReachDhtMarksTest, AHelpedWalkAsksAHeldDownQueryPeerWhereAHintNamesIt) {
  MarksNet net;
  Node* q_old = net.AddNode(OutsideAddress(20));
  Node* h = net.AddServer(3);
  net.MakeA({q_old, h});
  q_old->io->SetDropRate(1.0);
  net.Mark(q_old->peer_id, q_old->ma);
  Node* q = net.AddServer(21, q_old);
  h->names = {{q->peer_id, q->ma}};
  std::optional<DhtClient::HelpWalked> walked;
  net.client->WalkForAsker("asker", MarksNet::Nobody(1), std::chrono::milliseconds(DhtClient::kLookupBudgetMs),
                           [&walked](DhtClient::HelpWalked result) { walked = std::move(result); });
  net.PumpUntil([&] { return walked.has_value(); });
  ASSERT_TRUE(walked.has_value());
  EXPECT_GT(q->find_peer_asks, 0u) << "asked where H named it";
  EXPECT_EQ(net.client->OutboundStats().reach_held_asked_elsewhere, 0u) << "a query peer is no held-down peer";
}

// A helped walk passes a held-down table entry over wherever its mark holds it: here the mark is at another address
// than the entry's (its last failure was taken where a record named it), and the entry is still not asked for the
// asker (docs/DHT.md § 4.2: an asker's target is no reason to dial a held-down peer).
TEST(ReachDhtMarksTest, AHelpedWalkPassesOverATableEntryHeldDownElsewhere) {
  MarksNet net;
  Node* q = net.AddServer(2);
  Node* x = net.AddServer(20);
  net.MakeA({q});
  net.InTable(*x, x->ma);
  const std::string elsewhere = pp::amp::FormatAdpMultiaddr(OutsideAddress(21), x->peer_id).valueOr("");
  ASSERT_FALSE(elsewhere.empty());
  net.Mark(x->peer_id, elsewhere);
  std::optional<DhtClient::HelpWalked> walked;
  net.client->WalkForAsker("asker", MarksNet::Nobody(1), std::chrono::milliseconds(DhtClient::kLookupBudgetMs),
                           [&walked](DhtClient::HelpWalked result) { walked = std::move(result); });
  net.PumpUntil([&] { return walked.has_value(); });
  ASSERT_TRUE(walked.has_value());
  EXPECT_EQ(x->find_peer_asks, 0u) << "passed over for the asker";
  EXPECT_EQ(net.FailedDials(x->peer_id), 0u);
  EXPECT_GT(q->find_peer_asks, 0u);
  EXPECT_TRUE(net.table->Contains(x->peer_id));
}

// k = 3: the three entries closest to the target are held down at their addresses, two more farther out are not. The
// host's own walk passes the three over and seeds the next two in their place, and asks them.
TEST(ReachDhtMarksTest, AWalkSeedsTheKClosestEntriesNotPassedOver) {
  MarksNet net;
  Node* q = net.AddServer(2);
  net.MakeA({q}, /*k=*/3);
  std::vector<Node*> entries;
  for (uint8_t i = 0; i < 60 && entries.size() < 5; ++i) {
    Node* node = net.AddServer(static_cast<uint8_t>(30 + i));
    ASSERT_TRUE(net.a->runtime->RegisterEndpoint(node->peer_id, node->ma).isOk());
    if (net.client->NoteHeard(node->peer_id, node->ma) == DhtRoutingTable::Heard::Added) {
      entries.push_back(node);
    }
  }
  ASSERT_EQ(entries.size(), 5u);
  ASSERT_EQ(net.table->Size(), 5u);
  const std::string target = MarksNet::Nobody(1);
  const DhtKey target_key = *DhtKeyOfPeerId(target);
  std::sort(entries.begin(), entries.end(), [&](const Node* x, const Node* y) {
    return DhtCloser(target_key, *DhtKeyOfPeerId(x->peer_id), *DhtKeyOfPeerId(y->peer_id));
  });
  for (size_t i = 0; i < 3; ++i) {
    net.Mark(entries[i]->peer_id, entries[i]->ma);
  }
  (void)net.Walk(target);
  for (size_t i = 0; i < 3; ++i) {
    EXPECT_EQ(entries[i]->find_peer_asks, 0u) << "held down: passed over " << i;
  }
  for (size_t i = 3; i < 5; ++i) {
    EXPECT_GT(entries[i]->find_peer_asks, 0u) << "seeded in the place of one passed over " << i;
  }
}

/** A node that only signs (no stack): a target whose record others hold. */
Node Signer(const uint8_t net) {
  Node node;
  auto keys = crypto::MlDsa::GenerateKeyPair();
  EXPECT_TRUE(static_cast<bool>(keys));
  node.identity.ml_dsa_secret_key = std::move(keys->secret_key);
  node.identity.ml_dsa_public_key = std::move(keys->public_key);
  node.peer_id = test::DeriveTestPeerId(node.identity.ml_dsa_public_key).valueOr("");
  node.ma = pp::amp::FormatAdpMultiaddr(OutsideAddress(net), node.peer_id).valueOr("");
  return node;
}

// The dial book after an ask at a hint's address that nobody answers (docs/DHT.md § 4.2, § 4.4): put back as it was
// known, unless a record held for the peer names that address. Nobody is at the hint's address: A's dial there gives
// up in two seconds, after the walk let the slow ask go.

/** `peer`'s address at OutsideAddress(`net`): where nobody is. */
std::string AddressOf(const Node& peer, const uint8_t net) {
  return pp::amp::FormatAdpMultiaddr(OutsideAddress(net), peer.peer_id).valueOr("");
}

/** A finds `peer`'s record naming `at` (seq 2) and registers its address unproven, as a caller of FindPeer does. */
void HoldAndRegister(MarksNet& net, const Node& peer, const std::string& at) {
  net.found->Put(DhtFoundRecords::kSelf, SignedRecord(peer, {at}, 2));
  ASSERT_TRUE(net.a->runtime->RegisterEndpoint(peer.peer_id, at, pp::amp::AddressProof::Unproven).isOk());
}

std::string FirstAddress(const MarksNet& net, const Node& peer) {
  return net.a->runtime->PreferredMultiaddr(peer.peer_id).value_or("");
}

/**
 * X is held down at E, its table entry's; H names it at E2, where its own record names it too (Y holds the record,
 * and H names Y). The walk for X asks it at E2 (put back after: E) and takes Y's record; the ask at E2 is slow, so
 * the walk ends without it, and A registers the record's address, E2. The ask then fails: E2 stays first. With the
 * record naming E3 and nothing registered since, the book is put back as it was known: E first.
 */
TEST(ReachDhtPutBackTest, AHeldDownPeersHintAddressNamedByTheRecordHeldStaysFirst) {
  for (const bool record_names_hint : {true, false}) {
    MarksNet net;
    Node* q = net.AddServer(2);
    Node* h = net.AddServer(3);
    Node* y = net.AddServer(4);
    const Node x = Signer(20); // nobody at E
    net.MakeA({q});
    net.InTable(x, x.ma);
    net.Mark(x.peer_id, x.ma);
    const std::string e2 = AddressOf(x, 21);
    const std::string named = record_names_hint ? e2 : AddressOf(x, 22);
    q->names = {{h->peer_id, h->ma}};
    h->names = {{x.peer_id, e2}, {y->peer_id, y->ma}};
    y->records = {SignedRecord(x, {named}, 2)};
    std::optional<DhtFindRoe> result;
    net.client->FindPeer(x.peer_id, [&](DhtFindRoe found) {
      if (found && record_names_hint) { // the caller registers the record's address
        (void)net.a->runtime->RegisterEndpoint(x.peer_id, PeerRoutingRecordDialAddr(found.value().record),
                                               pp::amp::AddressProof::Unproven);
      }
      result = std::move(found);
    });
    net.PumpUntil([&] { return result.has_value(); });
    ASSERT_TRUE(result.has_value() && result->isOk()) << record_names_hint;
    EXPECT_EQ(result->value().record.multiaddrs, std::vector<std::string>{named});
    EXPECT_EQ(net.FailedDials(x.peer_id), 0u) << "the slow ask at E2 was let go before it failed";
    ASSERT_EQ(FirstAddress(net, x), e2) << record_names_hint;
    net.PumpUntil([&] { return net.FailedDials(x.peer_id) >= 1; });
    ASSERT_EQ(net.FailedDials(x.peer_id), 1u) << "the ask at E2 failed";
    EXPECT_EQ(FirstAddress(net, x), record_names_hint ? e2 : x.ma) << record_names_hint;
  }
}

// The other order: the ask at E2 fails first and the book is put back (E); the record found after registers E2, which
// is first from then on.
TEST(ReachDhtPutBackTest, ARecordRegisteredAfterTheHintFailedIsFirst) {
  MarksNet net;
  Node* q = net.AddServer(2);
  const Node x = Signer(20);
  net.MakeA({q});
  net.InTable(x, x.ma);
  net.Mark(x.peer_id, x.ma);
  const std::string e2 = AddressOf(x, 21);
  q->names = {{x.peer_id, e2}};
  (void)net.Walk(MarksNet::Nobody(1));
  ASSERT_EQ(net.FailedDials(x.peer_id), 1u) << "asked at E2, which failed";
  EXPECT_EQ(net.client->OutboundStats().reach_held_asked_elsewhere, 1u);
  EXPECT_EQ(FirstAddress(net, x), x.ma) << "put back";
  HoldAndRegister(net, x, e2);
  EXPECT_EQ(FirstAddress(net, x), e2);
}

// A query peer (never held down), silent at E, is asked again at E2, where a hint names it (E dialled first before).
// While that ask is out, A comes to hold its record naming E2 and registers it: when the ask fails, E2 stays first.
TEST(ReachDhtPutBackTest, AQueryPeerAskedAgainAtAHintAddressTheRecordHeldNamesKeepsIt) {
  MarksNet net;
  Node* q_old = net.AddNode(OutsideAddress(20));
  Node* q2 = net.AddServer(3);
  net.MakeA({q_old, q2});
  q_old->io->SetDropRate(1.0);
  const std::string e = q_old->ma;
  const std::string e2 = AddressOf(*q_old, 21);
  q2->names = {{q_old->peer_id, e2}};
  std::optional<DhtFindRoe> result;
  net.client->FindPeer(MarksNet::Nobody(1), [&result](DhtFindRoe r) { result = std::move(r); });
  net.PumpUntil([&] { return FirstAddress(net, *q_old) == e2; });
  ASSERT_EQ(FirstAddress(net, *q_old), e2) << "asked again at E2";
  ASSERT_EQ(net.FailedDials(q_old->peer_id), 1u) << "silent at E";
  HoldAndRegister(net, *q_old, e2);
  net.PumpUntil([&] { return net.FailedDials(q_old->peer_id) >= 2; });
  ASSERT_EQ(net.FailedDials(q_old->peer_id), 2u) << "the ask at E2 failed";
  EXPECT_EQ(FirstAddress(net, *q_old), e2) << "not E, the address dialled first before";
  net.PumpUntil([&] { return result.has_value(); });
  EXPECT_TRUE(result.has_value());
}

// Z, a peer A knew no address for, is asked where a hint names it (E2, registered for the ask). While that ask is out,
// A comes to hold Z's record naming E2 and registers it: when the ask fails, E2 stays, for the host's own walk and for
// a walk helped for an asker alike.
TEST(ReachDhtPutBackTest, APeerRegisteredForTheAskAtAnAddressTheRecordHeldNamesKeepsIt) {
  for (const bool helped : {false, true}) {
    MarksNet net;
    Node* q = net.AddServer(2);
    const Node z = Signer(20);
    net.MakeA({q});
    const std::string e2 = AddressOf(z, 21);
    q->names = {{z.peer_id, e2}};
    bool ended = false;
    if (helped) {
      net.client->WalkForAsker("asker", MarksNet::Nobody(1), std::chrono::milliseconds(DhtClient::kLookupBudgetMs),
                               [&ended](DhtClient::HelpWalked) { ended = true; });
    } else {
      net.client->FindPeer(MarksNet::Nobody(1), [&ended](DhtFindRoe) { ended = true; });
    }
    net.PumpUntil([&] { return FirstAddress(net, z) == e2; });
    ASSERT_EQ(FirstAddress(net, z), e2) << "registered for the ask: " << helped;
    HoldAndRegister(net, z, e2);
    net.PumpUntil([&] { return net.FailedDials(z.peer_id) >= 1; });
    ASSERT_EQ(net.FailedDials(z.peer_id), 1u) << "the ask at E2 failed: " << helped;
    net.PumpUntil([&] { return ended; });
    EXPECT_TRUE(ended) << helped;
    EXPECT_EQ(FirstAddress(net, z), e2) << "not taken back: " << helped;
  }
}

/** X in A's table at E (at `net`), now silent there; X itself at E2 (at `net` + 1), a server. */
struct Moved {
  Node* x_old = nullptr;
  Node* x = nullptr;
  std::string e;
  std::string e2;
};

Moved MovedEntry(MarksNet& net, const uint8_t at = 20) {
  Moved moved;
  moved.x_old = net.AddNode(OutsideAddress(at));
  moved.x_old->io->SetDropRate(1.0);
  moved.e = moved.x_old->ma;
  net.InTable(*moved.x_old, moved.e);
  moved.x = net.AddServer(static_cast<uint8_t>(at + 1), moved.x_old);
  moved.e2 = moved.x->ma;
  return moved;
}

/** A's link to `peer` idles out (nobody sends on it). */
void IdleOut(MarksNet& net, const Node& peer) {
  net.PumpUntil([&] { return !net.a->runtime->IsConnected(peer.peer_id); }, 6000);
  ASSERT_FALSE(net.a->runtime->IsConnected(peer.peer_id));
}

// X, held down at E (where A's entry holds it), links in from E2. A asks it at once, over that link, for its own
// record: newer than the one A holds, it names E2, so the entry moves to E2, the dial book names E2 first, and the
// record is kept as found. Once the link idles out, a walk asks X at E2 and finds what X holds.
TEST(ReachDhtFollowTest, AnEntryHeldDownFollowsItsPeerLinkingInFromANewAddress) {
  MarksNet net;
  Node* q = net.AddServer(2);
  net.MakeA({q});
  const Moved m = MovedEntry(net);
  const std::string x_id = m.x->peer_id;
  net.found->Put(DhtFoundRecords::kSelf, SignedRecord(*m.x, {m.e}, 1));
  net.Mark(x_id, m.e);
  const Node target = Signer(200);
  m.x->records = {SignedRecord(*m.x, {m.e2}, 2), SignedRecord(target, {target.ma})};

  net.LinkIn(*m.x);
  net.PumpUntil([&] { return net.client->OutboundStats().follow_moved > 0; }, 2000);
  const DhtClient::Stats stats = net.client->OutboundStats();
  EXPECT_EQ(stats.follow_asks, 1u);
  EXPECT_EQ(stats.follow_moved, 1u);
  EXPECT_EQ(m.x->asked_for[x_id], 1u) << "asked for its own record, once";
  ASSERT_TRUE(net.table->Find(x_id).has_value());
  EXPECT_EQ(net.table->Find(x_id)->multiaddr, m.e2) << "the entry follows its peer";
  EXPECT_EQ(net.a->runtime->PreferredMultiaddr(x_id).value_or(""), m.e2) << "dialled at E2 first";
  const std::optional<PeerRoutingRecord> found = net.found->Get(DhtFoundRecords::kSelf, x_id);
  ASSERT_TRUE(found.has_value());
  EXPECT_EQ(found->seq, 2) << "kept as found";

  IdleOut(net, *m.x);
  const DhtFindRoe walked = net.Walk(target.peer_id);
  ASSERT_TRUE(static_cast<bool>(walked)) << "found through X at E2";
  EXPECT_GE(m.x->asked_for[target.peer_id], 1u);
}

// The same for X not held down: it links in from E2, another address than the entry's. With no record of X held, any
// record of its own is newer. The entry is counted from then on under the network of the link it came in on.
TEST(ReachDhtFollowTest, AnEntryFollowsItsPeerLinkingInFromAnotherAddress) {
  MarksNet net;
  Node* q = net.AddServer(2);
  net.MakeA({q});
  const Moved m = MovedEntry(net);
  const std::string x_id = m.x->peer_id;
  ASSERT_EQ(net.table->Find(x_id)->network, "ip4:203.0.20");
  m.x->records = {SignedRecord(*m.x, {m.e2}, 1)};
  net.LinkIn(*m.x);
  net.PumpUntil([&] { return net.client->OutboundStats().follow_moved > 0; }, 2000);
  EXPECT_EQ(net.client->OutboundStats().follow_moved, 1u);
  EXPECT_EQ(net.table->Find(x_id)->multiaddr, m.e2);
  EXPECT_EQ(net.table->Find(x_id)->network, "ip4:203.0.21");
}

// X, held down at E, links in from E itself: nothing to follow, so no ask. Its link up lifts the hold, so the next walk
// of A's own asks X at E while the link is up. Either way round: whether A's DHT hears the link before the reach record
// takes it or after.
TEST(ReachDhtFollowTest, AnEntryHeldDownLinkingInWhereItIsIsAskedByTheNextWalk) {
  for (const bool dht_hears_first : {true, false}) {
    MarksNet net;
    net.dht_hears_first = dht_hears_first;
    Node* q = net.AddServer(2);
    Node* x = net.AddServer(20);
    net.MakeA({q});
    net.InTable(*x, x->ma);
    net.Mark(x->peer_id, x->ma);
    x->records = {SignedRecord(*x, {x->ma}, 1)};
    net.LinkIn(*x);
    net.PumpUntil([] { return false; }, 200);
    EXPECT_EQ(net.client->OutboundStats().follow_asks, 0u) << dht_hears_first;
    EXPECT_EQ(x->find_peer_asks, 0u) << dht_hears_first;
    const std::string target = MarksNet::Nobody(1);
    (void)net.Walk(target);
    EXPECT_GE(x->asked_for[target], 1u) << "asked by the walk " << dht_hears_first;
    EXPECT_EQ(x->asked_for[x->peer_id], 0u) << dht_hears_first;
    EXPECT_EQ(net.client->OutboundStats().follow_asks, 0u) << dht_hears_first;
    EXPECT_EQ(net.table->Find(x->peer_id)->multiaddr, x->ma) << dht_hears_first;
  }
}

// The new address is X's word: registered unproven. A dial that fails there takes nothing from the record.
TEST(ReachDhtFollowTest, TheNewAddressIsRegisteredUnproven) {
  MarksNet net;
  Node* q = net.AddServer(2);
  net.MakeA({q});
  const Moved m = MovedEntry(net);
  const std::string x_id = m.x->peer_id;
  m.x->records = {SignedRecord(*m.x, {m.e2}, 1)};
  net.LinkIn(*m.x);
  net.PumpUntil([&] { return net.client->OutboundStats().follow_moved > 0; }, 2000);
  ASSERT_EQ(net.client->OutboundStats().follow_moved, 1u);
  IdleOut(net, *m.x);
  m.x->io->SetDropRate(1.0); // silent at E2 too
  (void)net.Walk(MarksNet::Nobody(1));
  ASSERT_GE(net.FailedDials(x_id), 1u) << "asked at E2";
  for (const pp::amp::LinkEvent& event : net.failed[x_id]) {
    EXPECT_EQ(std::count(event.proved_addresses_tried.begin(), event.proved_addresses_tried.end(), m.e2), 0)
        << "E2 is not proved";
  }
}

// A record older than the one held changes nothing: the entry, the dial book and the record held stay. One at the seq
// held (here naming E2, where the one held names E) is not kept again nor registered, and moves the entry by the
// link's IP: to E2.
TEST(ReachDhtFollowTest, ARecordOlderThanHeldChangesNothingAndOneAtItsSeqOnlyMovesTheEntry) {
  for (const int64_t answered_seq : {int64_t{1}, int64_t{2}}) {
    const bool equal = answered_seq == 2;
    MarksNet net;
    Node* q = net.AddServer(2);
    net.MakeA({q});
    const Moved m = MovedEntry(net);
    const std::string x_id = m.x->peer_id;
    net.found->Put(DhtFoundRecords::kSelf, SignedRecord(*m.x, {m.e}, 2));
    m.x->records = {SignedRecord(*m.x, {m.e2}, answered_seq)};
    net.LinkIn(*m.x);
    net.PumpUntil(
        [&net] {
          const DhtClient::Stats s = net.client->OutboundStats();
          return s.follow_not_newer + s.follow_moved > 0;
        },
        2000);
    const DhtClient::Stats stats = net.client->OutboundStats();
    EXPECT_EQ(stats.follow_asks, 1u) << answered_seq;
    EXPECT_EQ(stats.follow_not_newer, equal ? 0u : 1u) << answered_seq;
    EXPECT_EQ(stats.follow_moved, equal ? 1u : 0u) << answered_seq;
    EXPECT_EQ(net.table->Find(x_id)->multiaddr, equal ? m.e2 : m.e) << answered_seq;
    EXPECT_NE(net.a->runtime->PreferredMultiaddr(x_id).value_or(""), m.e2) << answered_seq;
    EXPECT_EQ(net.found->Get(DhtFoundRecords::kSelf, x_id)->multiaddrs, std::vector<std::string>{m.e}) << answered_seq;
  }
}

// A record that is not X's own changes nothing: one naming X signed by another key, or one of another peer.
TEST(ReachDhtFollowTest, ARecordNotItsOwnChangesNothing) {
  for (const bool another_peer : {false, true}) {
    MarksNet net;
    Node* q = net.AddServer(2);
    net.MakeA({q});
    const Moved m = MovedEntry(net);
    const std::string x_id = m.x->peer_id;
    const Node y = Signer(30);
    if (another_peer) {
      m.x->any_records = true;
      m.x->records = {SignedRecord(y, {y.ma}, 5)};
    } else {
      PeerRoutingRecord forged = SignedRecord(y, {m.e2}, 5);
      forged.peer_id = x_id; // X's name, Y's signature
      m.x->records = {forged};
    }
    net.LinkIn(*m.x);
    net.PumpUntil([&] { return m.x->asked_for[x_id] > 0; }, 2000);
    net.PumpUntil([] { return false; }, 200); // the answer settles
    ASSERT_EQ(m.x->asked_for[x_id], 1u) << another_peer;
    const DhtClient::Stats stats = net.client->OutboundStats();
    EXPECT_EQ(stats.follow_moved, 0u) << another_peer;
    EXPECT_EQ(stats.follow_not_newer, 0u) << another_peer;
    EXPECT_EQ(net.table->Find(x_id)->multiaddr, m.e) << another_peer;
    EXPECT_NE(net.a->runtime->PreferredMultiaddr(x_id).value_or(""), m.e2) << another_peer;
    EXPECT_FALSE(net.found->Get(DhtFoundRecords::kSelf, x_id).has_value()) << another_peer;
    EXPECT_FALSE(net.found->Get(DhtFoundRecords::kSelf, y.peer_id).has_value()) << another_peer;
  }
}

// X never answers: one ask, one timeout, nothing changes. The ask keeps nothing warm: the link idles out by the ask's
// timeout and the link's own idle time.
TEST(ReachDhtFollowTest, NoAnswerIsOneTimeoutAndHoldsNoLink) {
  MarksNet net;
  Node* q = net.AddServer(2);
  net.MakeA({q});
  const Moved m = MovedEntry(net);
  const std::string x_id = m.x->peer_id;
  m.x->silent = true;
  const int64_t linked_at = net.Now();
  net.LinkIn(*m.x);
  bool warm = false;
  net.PumpUntil(
      [&] {
        warm = warm || net.a->runtime->SnapshotByDialKey(x_id).keepalive_tier != pp::amp::KeepaliveTier::None;
        return !net.a->runtime->IsConnected(x_id);
      },
      6000);
  ASSERT_FALSE(net.a->runtime->IsConnected(x_id)) << "the link idled out";
  EXPECT_FALSE(warm) << "the ask held the link warm";
  const int64_t ask_timeout_ms = MeshDhtConfig{}.find_peer_timeout_ms;
  EXPECT_LE(net.Now() - linked_at, ask_timeout_ms + pp::adp::kAliveTimeoutMs + 1000);
  const DhtClient::Stats stats = net.client->OutboundStats();
  EXPECT_EQ(stats.follow_asks, 1u);
  EXPECT_EQ(m.x->asked_for[x_id], 1u) << "asked once";
  EXPECT_EQ(stats.follow_moved + stats.follow_not_newer, 0u);
  EXPECT_EQ(net.table->Find(x_id)->multiaddr, m.e);
}

// The ask goes over the link the peer came in on, and only there: with that link gone before it went out, it fails at
// once, and nothing dials the address the entry holds.
TEST(ReachDhtFollowTest, TheAskNeverDials) {
  MarksNet net;
  Node* q = net.AddServer(2);
  net.MakeA({q});
  const Moved m = MovedEntry(net);
  const std::string x_id = m.x->peer_id;
  net.LinkIn(*m.x);
  net.PumpUntil([&] { return m.x->asked_for[x_id] > 0; }, 2000);
  ASSERT_FALSE(net.connected.empty());
  const pp::amp::LinkEvent link_in = net.connected.back();
  net.LinkOut(*m.x);
  net.clock->Advance(DhtClient::kFollowAskHoldTopMs); // X may be asked again (it answered: its hold doubled)
  net.client->OnLinkEvent(link_in);                   // its word arrives after the link went
  net.PumpUntil([] { return false; }, 1000);
  EXPECT_EQ(net.client->OutboundStats().follow_asks, 2u);
  EXPECT_EQ(net.FailedDials(x_id), 0u) << "nothing dialled X";
  EXPECT_FALSE(net.a->runtime->IsConnected(x_id));
  EXPECT_EQ(m.x->asked_for[x_id], 1u);
}

// Nothing to follow: a peer the table does not know, and an entry linking in at the address the entry holds, not held
// down.
TEST(ReachDhtFollowTest, NoAskForAStrangerOrAnEntryLinkingInWhereItIs) {
  MarksNet net;
  Node* q = net.AddServer(2);
  Node* stranger = net.AddServer(30);
  Node* y = net.AddServer(31);
  net.MakeA({q});
  net.InTable(*y, y->ma);
  net.LinkIn(*stranger);
  net.LinkIn(*y);
  net.PumpUntil([] { return false; }, 200);
  EXPECT_EQ(net.client->OutboundStats().follow_asks, 0u);
  EXPECT_EQ(stranger->find_peer_asks, 0u);
  EXPECT_EQ(y->find_peer_asks, 0u);
}

// One ask a peer a minute: X linking in again and again from changing addresses within the minute is asked once (the
// same link's word again too), and takes one of the minute's asks: another peer linking in is still asked. Its answers
// move its entry, so the next minute X is asked again.
TEST(ReachDhtFollowTest, OneAskAPeerAMinute) {
  MarksNet net;
  Node* q = net.AddServer(2);
  net.MakeA({q});
  const Moved m = MovedEntry(net); // X's record names E2: its entry moves there, and the other link ins are elsewhere
  const std::string x_id = m.x->peer_id;
  m.x->records = {SignedRecord(*m.x, {m.e2}, 1)};
  net.LinkIn(*m.x);
  net.PumpUntil([&] { return m.x->asked_for[x_id] > 0; }, 2000);
  const int64_t asked_at = net.Now(); // no earlier than the ask
  ASSERT_FALSE(net.connected.empty());
  net.client->OnLinkEvent(net.connected.back()); // the same Connected again
  net.LinkOut(*m.x);
  const Moved y = MovedEntry(net, 30);
  net.LinkIn(*y.x);
  net.PumpUntil([&] { return y.x->asked_for[y.x->peer_id] > 0; }, 2000);
  constexpr uint8_t kLinkIns = 2 * DhtClient::kUpkeepAsksPerMinute;
  std::vector<Node*> xs;
  for (uint8_t i = 0; i < kLinkIns; ++i) {
    xs.push_back(net.AddServer(static_cast<uint8_t>(40 + i), m.x_old));
    net.LinkIn(*xs.back());
    net.PumpUntil([] { return false; }, 20);
    net.LinkOut(*xs.back());
  }
  ASSERT_LT(net.Now() - asked_at, DhtClient::kFollowAskPerPeerMs) << "within the minute";
  size_t x_asks = m.x->asked_for[x_id];
  for (Node* x : xs) {
    x_asks += x->asked_for[x_id];
  }
  DhtClient::Stats stats = net.client->OutboundStats();
  EXPECT_EQ(x_asks, 1u) << "X asked once in the minute";
  EXPECT_EQ(y.x->asked_for[y.x->peer_id], 1u) << "another peer still asked";
  EXPECT_EQ(stats.follow_asks, 2u);
  EXPECT_EQ(stats.follow_dropped, 0u) << "X took one of the minute's asks";

  EXPECT_EQ(stats.follow_moved, 1u);
  net.clock->Advance(asked_at + DhtClient::kFollowAskPerPeerMs - net.Now());
  xs.front()->records = {SignedRecord(*m.x, {xs.front()->ma}, 2)};
  net.LinkIn(*xs.front());
  net.PumpUntil([&] { return xs.front()->asked_for[x_id] > 0; }, 2000);
  EXPECT_EQ(xs.front()->asked_for[x_id], 1u) << "asked again the next minute";
  stats = net.client->OutboundStats();
  EXPECT_EQ(stats.follow_asks, 3u);
}

// At most kUpkeepAsksPerMinute asks a minute in all: the link in past it, from another peer, is dropped (counted), not
// queued, and that peer is not held to a minute of its own: once the first ask is a minute old, its next link in asks.
TEST(ReachDhtFollowTest, TheMinutesCeilingDropsTheAskPastIt) {
  MarksNet net;
  Node* q = net.AddServer(2);
  net.MakeA({q});
  std::vector<Moved> moved; // none answers a record: each entry stays where it was, and each link in is from elsewhere
  for (size_t i = 0; i <= DhtClient::kUpkeepAsksPerMinute; ++i) {
    moved.push_back(MovedEntry(net, static_cast<uint8_t>(20 + 2 * i)));
  }
  int64_t first = 0; // no earlier than the first ask
  for (size_t i = 0; i < DhtClient::kUpkeepAsksPerMinute; ++i) {
    net.LinkIn(*moved[i].x);
    net.PumpUntil([&] { return moved[i].x->asked_for[moved[i].x->peer_id] > 0; }, 2000);
    first = i == 0 ? net.Now() : first;
    net.LinkOut(*moved[i].x);
  }
  EXPECT_EQ(net.client->OutboundStats().follow_asks, DhtClient::kUpkeepAsksPerMinute);
  Node* last = moved.back().x;
  net.LinkIn(*last);
  net.PumpUntil([] { return false; }, 200);
  ASSERT_LT(net.Now() - first, DhtAskBudget::kWindowMs) << "within the minute";
  DhtClient::Stats stats = net.client->OutboundStats();
  EXPECT_EQ(stats.follow_asks, DhtClient::kUpkeepAsksPerMinute);
  EXPECT_EQ(stats.follow_dropped, 1u);
  EXPECT_EQ(last->asked_for[last->peer_id], 0u) << "dropped";
  net.LinkOut(*last);
  net.clock->Advance(first + DhtAskBudget::kWindowMs - net.Now());
  EXPECT_EQ(last->asked_for[last->peer_id], 0u) << "nothing waited for the minute";
  net.LinkIn(*last);
  net.PumpUntil([&] { return last->asked_for[last->peer_id] > 0; }, 2000);
  stats = net.client->OutboundStats();
  EXPECT_EQ(stats.follow_asks, DhtClient::kUpkeepAsksPerMinute + 1);
  EXPECT_EQ(stats.follow_dropped, 1u);
}

// The entry moves only to an address of the record on the IP X linked in from, the port the record's: (a) its record
// names that IP at another port; (b) only another IP: nothing moves, counted, the record kept and its address
// registered all the same; (c) several, one on that IP, not the first: that one; (d) X links in over IPv6 (the bytes
// of the IPv4 address the record names) and the record names IPv4 alone: nothing moves.
TEST(ReachDhtFollowTest, TheEntryMovesOnlyToTheRecordsAddressOnTheIPItsPeerLinkedInFrom) {
  struct Case {
    const char* name;
    bool v6;
    std::vector<pp::adp::IpEndpoint> named;
    int moves_to; // index into named, or -1
  };
  const pp::adp::IpEndpoint ip2_other_port = pp::adp::IpEndpoint::V4(203, 0, 21, 1, 2000);
  const pp::adp::IpEndpoint ip3 = pp::adp::IpEndpoint::V4(203, 0, 22, 1, 1000);
  const pp::adp::IpEndpoint ip4 = pp::adp::IpEndpoint::V4(203, 0, 23, 1, 1000);
  const std::vector<Case> cases = {
      {"(a) IP2, the record's port", false, {ip2_other_port}, 0},
      {"(b) IP3 only", false, {ip3}, -1},
      {"(c) one of several on IP2", false, {ip3, ip2_other_port, ip4}, 1},
      {"(d) IPv6 link, IPv4 record", true, {OutsideAddress(21)}, -1},
  };
  for (const Case& c : cases) {
    MarksNet net;
    Node* q = net.AddServer(2);
    net.MakeA({q});
    Node* x_old = net.AddNode(OutsideAddress(20));
    x_old->io->SetDropRate(1.0);
    const std::string e = x_old->ma;
    net.InTable(*x_old, e);
    pp::adp::IpEndpoint from = OutsideAddress(21); // IP2
    if (c.v6) {
      std::array<uint8_t, 16> bytes{};
      std::copy_n(from.addr.begin(), 4, bytes.begin());
      from = pp::adp::IpEndpoint::V6(bytes, from.port);
    }
    Node* x = net.AddNode(from, x_old);
    net.Serve(*x);
    std::vector<std::string> named;
    for (const pp::adp::IpEndpoint& at : c.named) {
      named.push_back(pp::amp::FormatAdpMultiaddr(at, x->peer_id).valueOr(""));
    }
    x->records = {SignedRecord(*x, named, 1)};
    net.LinkIn(*x);
    net.PumpUntil([&] { return net.found->Get(DhtFoundRecords::kSelf, x->peer_id).has_value(); }, 2000);
    net.PumpUntil([] { return false; }, 100);
    const DhtClient::Stats stats = net.client->OutboundStats();
    ASSERT_EQ(stats.follow_asks, 1u) << c.name;
    EXPECT_TRUE(net.found->Get(DhtFoundRecords::kSelf, x->peer_id).has_value()) << "kept as found " << c.name;
    EXPECT_EQ(net.a->runtime->PreferredMultiaddr(x->peer_id).value_or(""), named.front())
        << "its dial address registered " << c.name;
    if (c.moves_to >= 0) {
      EXPECT_EQ(stats.follow_moved, 1u) << c.name;
      EXPECT_EQ(stats.follow_not_there, 0u) << c.name;
      EXPECT_EQ(net.table->Find(x->peer_id)->multiaddr, named[static_cast<size_t>(c.moves_to)]) << c.name;
    } else {
      EXPECT_EQ(stats.follow_moved, 0u) << c.name;
      EXPECT_EQ(stats.follow_not_there, 1u) << c.name;
      EXPECT_EQ(net.table->Find(x->peer_id)->multiaddr, e) << c.name;
    }
  }
}

/** `peer` links in, its answer (if any) settles, and it links out. */
void LinkInAndOut(MarksNet& net, Node& peer) {
  net.LinkIn(peer);
  net.PumpUntil([] { return false; }, 200);
  net.LinkOut(peer);
}

// An answer that moved nothing doubles X's hold: asked at 0, held to 2 minutes, then 4; an answer that moves its entry
// puts it back to the minute.
TEST(ReachDhtFollowTest, AnAnswerThatMovedNothingDoublesThePeersHoldAndAMoveEndsIt) {
  MarksNet net;
  Node* q = net.AddServer(2);
  net.MakeA({q});
  const Moved m = MovedEntry(net);
  net.found->Put(DhtFoundRecords::kSelf, SignedRecord(*m.x, {m.e}, 5));
  m.x->records = {SignedRecord(*m.x, {m.e2}, 4)}; // older than held: moves nothing
  const auto asks = [&net] { return net.client->OutboundStats().follow_asks; };
  const int64_t minute = DhtClient::kFollowAskPerPeerMs;

  const int64_t first = net.Now();
  LinkInAndOut(net, *m.x);
  ASSERT_EQ(asks(), 1u);
  net.clock->Advance(first + minute + 1000 - net.Now());
  LinkInAndOut(net, *m.x);
  EXPECT_EQ(asks(), 1u) << "held 2 minutes";
  net.clock->Advance(first + 2 * minute + 1000 - net.Now());
  const int64_t second = net.Now();
  LinkInAndOut(net, *m.x);
  ASSERT_EQ(asks(), 2u);
  net.clock->Advance(second + 3 * minute + 1000 - net.Now());
  LinkInAndOut(net, *m.x);
  EXPECT_EQ(asks(), 2u) << "held 4 minutes";
  net.clock->Advance(second + 4 * minute + 1000 - net.Now());
  const int64_t third = net.Now();
  m.x->records = {SignedRecord(*m.x, {m.e2}, 6)}; // newer: its entry moves to E2
  LinkInAndOut(net, *m.x);
  ASSERT_EQ(asks(), 3u);
  ASSERT_EQ(net.client->OutboundStats().follow_moved, 1u);
  net.clock->Advance(third + minute + 1000 - net.Now());
  Node* x3 = net.AddServer(22, m.x_old); // E2 is the entry's now: X links in from elsewhere
  LinkInAndOut(net, *x3);
  EXPECT_EQ(asks(), 4u) << "held the minute again";
}

// No answer leaves the hold as it is: a silent X is asked again a minute later, as one that never answered.
TEST(ReachDhtFollowTest, NoAnswerKeepsThePeersHold) {
  MarksNet net;
  Node* q = net.AddServer(2);
  net.MakeA({q});
  const Moved m = MovedEntry(net);
  m.x->silent = true;
  const int64_t first = net.Now();
  net.LinkIn(*m.x);
  IdleOut(net, *m.x); // the ask times out and the link idles out
  ASSERT_EQ(net.client->OutboundStats().follow_asks, 1u);
  net.clock->Advance(std::max<int64_t>(0, first + DhtClient::kFollowAskPerPeerMs + 1000 - net.Now()));
  LinkInAndOut(net, *m.x);
  EXPECT_EQ(net.client->OutboundStats().follow_asks, 2u);
  EXPECT_EQ(m.x->asked_for[m.x->peer_id], 2u);
}

// The ceiling's extreme: eight peers link in every 65 s from another port than their entry's, answering a record older
// than held, so their holds double. A ninth that moved links in after them in a round where they are held: it
// is asked within the ceiling, and its entry moves. Without the backoff the eight would take all 8 asks every round.
TEST(ReachDhtFollowTest, PeersBackedOffLeaveTheCeilingToOneThatMoved) {
  MarksNet net;
  Node* q = net.AddServer(2);
  net.MakeA({q});
  std::vector<Node*> eight;
  for (uint8_t i = 0; i < DhtClient::kUpkeepAsksPerMinute; ++i) {
    Node* p = net.AddServer(static_cast<uint8_t>(50 + i));
    pp::adp::IpEndpoint entry_at = p->addr;
    entry_at.port = 2000;
    const std::string e = pp::amp::FormatAdpMultiaddr(entry_at, p->peer_id).valueOr("");
    net.InTable(*p, e);
    net.found->Put(DhtFoundRecords::kSelf, SignedRecord(*p, {e}, 2));
    p->records = {SignedRecord(*p, {e}, 1)};
    eight.push_back(p);
  }
  const Moved ninth = MovedEntry(net, 70);
  ninth.x->records = {SignedRecord(*ninth.x, {ninth.e2}, 1)};
  constexpr int64_t kRoundMs = 65 * 1000;
  constexpr int kRounds = 7;
  constexpr int kNinthRound = 3;
  const int64_t start = net.Now();
  for (int round = 0; round < kRounds; ++round) {
    net.clock->Advance(std::max<int64_t>(0, start + round * kRoundMs - net.Now()));
    for (Node* p : eight) {
      LinkInAndOut(net, *p);
    }
    if (round == kNinthRound) {
      LinkInAndOut(net, *ninth.x);
      EXPECT_EQ(ninth.x->asked_for[ninth.x->peer_id], 1u) << "asked within the ceiling";
      EXPECT_EQ(net.table->Find(ninth.x->peer_id)->multiaddr, ninth.e2) << "its entry moved";
    }
  }
  for (Node* p : eight) {
    EXPECT_EQ(p->asked_for[p->peer_id], 3u) << "asked at rounds 0, 2 and 6: held 2, then 4 minutes";
  }
  const DhtClient::Stats stats = net.client->OutboundStats();
  EXPECT_EQ(stats.follow_not_newer, 3 * DhtClient::kUpkeepAsksPerMinute);
  EXPECT_EQ(stats.follow_moved, 1u);
  EXPECT_EQ(stats.follow_dropped, 0u);
}

// X moved; its new record is already held when its answer comes, at the same seq: (a) X STOREd it over the link it came
// in on, before the answer (the store took it, and its NoteHeard moved the entry to the record's dial address, E3);
// (b) a lookup of A's own found it before X linked in. X links in from E2: the entry moves to the record's address on
// that IP, and the hold is the minute's.
TEST(ReachDhtFollowTest, AnEntryFollowsItsPeerWhoseRecordIsAlreadyHeld) {
  for (const bool stored : {true, false}) {
    MarksNet net;
    Node* q = net.AddServer(2);
    net.MakeA({q});
    const Moved m = MovedEntry(net);
    const std::string x_id = m.x->peer_id;
    const std::string e3 = pp::amp::FormatAdpMultiaddr(OutsideAddress(22), x_id).valueOr("");
    const PeerRoutingRecord now_at = SignedRecord(*m.x, {e3, m.e2}, 2);
    m.x->records = {now_at};
    if (!stored) {
      net.found->Put(DhtFoundRecords::kSelf, now_at);
    }
    net.LinkIn(*m.x);
    net.PumpUntil([&] { return m.x->asked_for[x_id] > 0; }, 2000);
    if (stored) {
      const DhtClient::Stats before = net.client->OutboundStats();
      ASSERT_EQ(before.follow_moved + before.follow_not_newer + before.follow_not_there, 0u) << "not answered yet";
      // What A's server does with X's STORE: the record kept, and its dial address heard.
      ASSERT_TRUE(net.store->Put(now_at));
      ASSERT_NE(net.client->NoteHeard(x_id, PeerRoutingRecordDialAddr(now_at)), DhtRoutingTable::Heard::Rejected);
      ASSERT_EQ(net.table->Find(x_id)->multiaddr, e3);
    }
    net.PumpUntil([&] { return net.client->OutboundStats().follow_moved > 0; }, 2000);
    net.PumpUntil([] { return false; }, 100);
    const DhtClient::Stats stats = net.client->OutboundStats();
    EXPECT_EQ(stats.follow_asks, 1u) << stored;
    EXPECT_EQ(stats.follow_moved, 1u) << stored;
    EXPECT_EQ(stats.follow_not_newer, 0u) << stored;
    EXPECT_EQ(net.table->Find(x_id)->multiaddr, m.e2) << "on the IP it linked in from " << stored;
  }
}

} // namespace
} // namespace pp::mesh
