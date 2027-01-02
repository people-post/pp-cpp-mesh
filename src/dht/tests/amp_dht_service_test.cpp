#include "mesh/dht/AmpDhtProtocol.h"
#include "mesh/dht/DhtKey.h"
#include "mesh/dht/DhtRecordCodec.h"

#include "common/SettledWait.h"
#include "common/ValueJson.h"
#include "mesh/testing/mesh_test_harness.h"
#include "mesh/testing/mesh_triple_harness.h"
#include "mesh/testing/raw_json_exchange.h"

#include <gtest/gtest.h>

#include <atomic>
#include <ctime>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
namespace pp::mesh {
namespace {

TEST(AmpDhtProtocolTest, FindPeerReturnsBootstrapRecord) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("seed", harness->ma_b)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint("client", harness->ma_a)));

  AmpDhtProtocol seed(*harness->runtime_b);
  AmpDhtProtocol client(*harness->runtime_a);

  AmpDhtProtocolConfig seed_cfg;
  seed_cfg.local_peer_id = harness->peer_id_b;
  seed_cfg.listen_multiaddrs = {harness->ma_b};
  seed_cfg.device_signing_secret = harness->bob.ml_dsa_secret_key;
  seed_cfg.device_signing_public = harness->bob.ml_dsa_public_key;
  seed_cfg.participate = true;
  seed_cfg.publish_media_relay = true;
  seed_cfg.publish_circuit_relay = true;
  seed.Configure(seed_cfg);

  AmpDhtProtocolConfig client_cfg;
  client_cfg.local_peer_id = harness->peer_id_a;
  client_cfg.listen_multiaddrs = {harness->ma_a};
  client_cfg.device_signing_secret = harness->alice.ml_dsa_secret_key;
  client_cfg.device_signing_public = harness->alice.ml_dsa_public_key;
  client_cfg.query_peer_keys = {"seed"};
  client_cfg.participate = false;
  client.Configure(client_cfg);

  seed.Start();
  client.Start();
  seed.Tick();

  SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
  client.FindPeer(harness->peer_id_b, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
  harness->PumpUntil([&]() { return wait.IsSettled(); }, 1000);

  auto found = wait.Wait(std::chrono::seconds(5),
                         AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::Timeout, "find_peer timed out"));
  ASSERT_TRUE(static_cast<bool>(found)) << found.error().message;
  EXPECT_EQ(found->peer_id, harness->peer_id_b);
  EXPECT_FALSE(found->record.multiaddrs.empty());
  ASSERT_TRUE(found->record.capabilities.has_value());
  EXPECT_TRUE(found->record.capabilities->media_relay);
  EXPECT_TRUE(found->record.capabilities->circuit_relay);
  EXPECT_TRUE(VerifyPeerRoutingRecordStandalone(found->record)) << "carries its key: checkable by anyone";

  client.Stop();
  seed.Stop();
}

// A host builds the servers it serves (pp-specs mesh-node-boundary MB006): one that does not serve the DHT answers no
// lookup (no server, no handler). Serving builds one, started with the protocol; a participant always serves.
TEST(AmpDhtProtocolTest, AHostNotServingTheDhtAnswersNoLookupUntilItServes) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("seed", harness->ma_b)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint("client", harness->ma_a)));
  harness->runtime_b->SetRefuseUnhandledOpens(true); // as a product host does: no handler, refused at once

  AmpDhtProtocol seed(*harness->runtime_b);
  AmpDhtProtocol client(*harness->runtime_a);
  AmpDhtProtocolConfig seed_cfg;
  seed_cfg.local_peer_id = harness->peer_id_b;
  seed_cfg.listen_multiaddrs = {harness->ma_b};
  seed_cfg.device_signing_secret = harness->bob.ml_dsa_secret_key;
  seed_cfg.device_signing_public = harness->bob.ml_dsa_public_key;
  seed_cfg.participate = false;
  seed.Configure(seed_cfg);
  AmpDhtProtocolConfig client_cfg;
  client_cfg.local_peer_id = harness->peer_id_a;
  client_cfg.query_peer_keys = {"seed"};
  client.Configure(client_cfg);
  seed.Start();
  client.Start();
  EXPECT_FALSE(seed.IsServing());

  const auto find = [&]() {
    SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
    client.FindPeer(harness->peer_id_b,
                    [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
    harness->PumpUntil([&]() { return wait.IsSettled(); }, 1000);
    return wait.Wait(std::chrono::seconds(5),
                     AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::Timeout, "find_peer timed out"));
  };
  EXPECT_FALSE(static_cast<bool>(find())) << "nothing answers: the host serves no DHT";
  EXPECT_EQ(seed.Stats().inbound_find_peer, 0u);

  seed.SetServing(true);
  EXPECT_TRUE(seed.IsServing()) << "serving builds the server";
  seed.SetServing(false);
  EXPECT_FALSE(seed.IsServing());

  seed_cfg.participate = true; // a participant serves, whatever the host said
  seed.Configure(seed_cfg);
  EXPECT_TRUE(seed.IsServing());
  seed.Tick();                    // its self record
  client.ForgetNotServed("seed"); // held since it said "no DHT here"; its row now says it serves one
  auto found = find();
  ASSERT_TRUE(static_cast<bool>(found)) << found.error().message;
  EXPECT_EQ(found->peer_id, harness->peer_id_b);
  EXPECT_GT(seed.Stats().inbound_find_peer, 0u);

  client.Stop();
  seed.Stop();
}

// A lookup whose reply channel ends without an answer (read timeout here) settles with an error.
// It used to hang: its concurrency slot never came back, and after max_concurrent_lookups (4)
// such lookups every find_peer failed with ConcurrencyLimit for the process's lifetime.
TEST(AmpDhtProtocolTest, LookupToASilentPeerSettlesAndFreesItsSlot) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("seed", harness->ma_b)));

  // The "seed" accepts DHT channels and never answers.
  std::vector<std::shared_ptr<pp::amp::ChannelSession>> silent;
  harness->runtime_b->SetProtocolHandler(kDhtProtocolId, [&](pp::amp::LinkHandle, const std::string& remote_peer_id,
                                                             const uint32_t channel_id) {
    silent.push_back(harness->runtime_b->BindChannel(remote_peer_id, channel_id, pp::amp::ControlJsonChannelPolicy(),
                                                     [](Roe<std::vector<uint8_t>>) { return true; }));
  });

  AmpDhtProtocol client(*harness->runtime_a);
  AmpDhtProtocolConfig client_cfg;
  client_cfg.local_peer_id = harness->peer_id_a;
  client_cfg.listen_multiaddrs = {harness->ma_a};
  client_cfg.device_signing_secret = harness->alice.ml_dsa_secret_key;
  client_cfg.device_signing_public = harness->alice.ml_dsa_public_key;
  client_cfg.query_peer_keys = {"seed"};
  client.Configure(client_cfg);
  client.Start();

  for (int i = 0; i < 6; ++i) { // more than the default 4 concurrent lookups
    SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
    client.FindPeer("QmSomeoneElse", [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
    harness->PumpUntil([&]() { return wait.IsSettled(); }, 30000);
    ASSERT_TRUE(wait.IsSettled()) << "lookup " << i << " never settled";
    auto found =
        wait.Wait(std::chrono::seconds(1), AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::Timeout, "unsettled"));
    ASSERT_FALSE(static_cast<bool>(found));
    EXPECT_NE(found.error().GetCode(), AmpDhtProtocol::Err::ConcurrencyLimit) << "lookup " << i;
  }
  client.Stop();
  harness->runtime_b->SetProtocolHandler(kDhtProtocolId, {});
}

// The routing table admits participants: a node whose store was accepted, and a node that
// answered as a participant (with the dial address from its own record). docs/DHT.md § 4.2.
TEST(AmpDhtProtocolTest, ParticipantsEnterTheRoutingTable) {
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_r, h->ma_r)));
  ASSERT_TRUE(static_cast<bool>(h->runtime_b->RegisterEndpoint(h->peer_id_r, h->ma_r)));

  AmpDhtProtocol node_a(*h->runtime_a);
  AmpDhtProtocol node_r(*h->runtime_r);
  AmpDhtProtocol node_b(*h->runtime_b);
  const auto configure = [](AmpDhtProtocol& node, const std::string& peer_id, const std::string& ma,
                            const pp::amp::MshIdentity& id, std::vector<std::string> query_peers) {
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = peer_id;
    cfg.listen_multiaddrs = {ma};
    cfg.device_signing_secret = id.ml_dsa_secret_key;
    cfg.device_signing_public = id.ml_dsa_public_key;
    cfg.query_peer_keys = std::move(query_peers);
    cfg.participate = true;
    node.Configure(cfg);
    node.Start();
  };
  configure(node_r, h->peer_id_r, h->ma_r, h->relay, {});
  configure(node_a, h->peer_id_a, h->ma_a, h->alice, {h->peer_id_r});
  configure(node_b, h->peer_id_b, h->ma_b, h->bob, {h->peer_id_r});

  // Each publishes to R (a store) and looks R up (R answers with its own record).
  h->PumpUntil(
      [&]() {
        return node_r.RoutingTable().Contains(h->peer_id_a) && node_r.RoutingTable().Contains(h->peer_id_b) &&
               node_a.RoutingTable().Contains(h->peer_id_r) && node_b.RoutingTable().Contains(h->peer_id_r);
      },
      4000);
  EXPECT_TRUE(node_r.RoutingTable().Contains(h->peer_id_a));
  EXPECT_TRUE(node_r.RoutingTable().Contains(h->peer_id_b));
  ASSERT_TRUE(node_a.RoutingTable().Contains(h->peer_id_r));
  EXPECT_EQ(node_a.RoutingTable().Find(h->peer_id_r)->multiaddr, h->ma_r) << "from R's own record";
  EXPECT_FALSE(node_a.RoutingTable().Contains(h->peer_id_b)) << "never heard from B";
  EXPECT_EQ(node_r.Stats().routing_contacts, 2u);

  node_a.Stop();
  node_b.Stop();
  node_r.Stop();
}

// A hint the host's own lookup was given, and did not follow, waits as a candidate (docs/DHT.md § 4.2a). A looks up
// through its query peer R alone (`QueryPeers`, no hint followed); R's answer names B. A's tick pings B, whose pong
// says it takes part: B is admitted. While A starts, B is held down at A, so A's publish walk does not ask it. A host
// that does not take part keeps no candidates. A candidate whose ping nobody answers as a participant (B's DHT gone)
// is dropped, and the hint's address it registered leaves A's dial book. A hint's address is another peer's word: a
// ping's dial to it that nobody answers tried no proved address. When the record A holds for B names an address
// B is not at, and A's ping reaches B at another it knows, the entry is at the one the ping reached.
enum class Candidates { Admitted, NotTakingPart, PeerGone, PeerSilent, HeldRecordIsOld };
void HintsBecomeCandidates(const Candidates how) {
  const bool a_takes_part = how != Candidates::NotTakingPart;
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_r, h->ma_r)));
  ASSERT_TRUE(static_cast<bool>(h->runtime_b->RegisterEndpoint(h->peer_id_r, h->ma_r)));

  AmpDhtProtocol node_a(*h->runtime_a);
  AmpDhtProtocol node_r(*h->runtime_r);
  AmpDhtProtocol node_b(*h->runtime_b);
  std::atomic<bool> a_holds_b_down{true};
  const auto config = [](const std::string& peer_id, const std::string& ma, const pp::amp::MshIdentity& id,
                         std::vector<std::string> query_peers) {
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = peer_id;
    cfg.listen_multiaddrs = {ma};
    cfg.device_signing_secret = id.ml_dsa_secret_key;
    cfg.device_signing_public = id.ml_dsa_public_key;
    cfg.query_peer_keys = std::move(query_peers);
    cfg.participate = true;
    return cfg;
  };
  node_r.Configure(config(h->peer_id_r, h->ma_r, h->relay, {}));
  node_r.Start();
  pp::adp::IpEndpoint gone = h->addr_b;
  gone.port = static_cast<uint16_t>(gone.port + 1);
  const std::string ma_b_old = *pp::amp::FormatAdpMultiaddr(gone, h->peer_id_b); // nobody there
  const bool old_record = how == Candidates::HeldRecordIsOld;
  node_b.Configure(config(h->peer_id_b, old_record ? ma_b_old : h->ma_b, h->bob, {h->peer_id_r}));
  node_b.Start();
  h->PumpUntil([&]() { return node_r.RoutingTable().Contains(h->peer_id_b); }, 4000);
  ASSERT_TRUE(node_r.RoutingTable().Contains(h->peer_id_b));
  AmpDhtProtocolConfig cfg_a = config(h->peer_id_a, h->ma_a, h->alice, {h->peer_id_r});
  cfg_a.participate = a_takes_part;
  cfg_a.lookup = DhtLookupMode::QueryPeers;
  cfg_a.reach_held_down = [&](const std::string& peer_id) { return a_holds_b_down && peer_id == h->peer_id_b; };
  node_a.Configure(cfg_a);
  node_a.Start();
  h->PumpUntil([&]() { return false; }, 1000); // its publish ends; B is not asked
  ASSERT_FALSE(node_a.RoutingTable().Contains(h->peer_id_b));
  a_holds_b_down = false;

  SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
  node_a.FindPeer(h->peer_id_b, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
  h->PumpUntil([&]() { return wait.IsSettled(); }, 4000);
  auto found = wait.Wait(std::chrono::seconds(5), AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::Timeout, "unset"));
  ASSERT_TRUE(static_cast<bool>(found)) << found.error().message;
  h->PumpUntil([&]() { return false; }, 300);
  ASSERT_FALSE(node_a.RoutingTable().Contains(h->peer_id_b)) << "nobody asked B";
  EXPECT_EQ(node_b.Stats().inbound_find_peer, 0u);
  if (old_record) {
    ASSERT_EQ(PeerRoutingRecordDialAddr(found.value().record), ma_b_old) << "A holds a record naming where B is not";
    ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_b, h->ma_b))) << "A knows where B is";
  }

  if (!a_takes_part) {
    EXPECT_EQ(node_a.RoutingTable().CandidateCount(), 0u) << "taking part only";
    node_a.Tick();
    h->PumpUntil([&]() { return false; }, 300);
    EXPECT_EQ(node_a.Stats().candidate_pings, 0u);
    EXPECT_FALSE(node_a.RoutingTable().Contains(h->peer_id_b));
  } else if (how == Candidates::PeerSilent) {
    // The hint is another peer's word: registered unproved, so the ping's dial to it, which B never answers, tried no
    // proved address.
    ASSERT_EQ(node_a.RoutingTable().CandidateCount(), 1u);
    ASSERT_FALSE(h->runtime_a->PreferredMultiaddr(h->peer_id_b).has_value()) << "no address known for B before";
    std::vector<pp::amp::LinkEvent> failed_to_b;
    (void)h->runtime_a->AddLinkEventListener([&](const pp::amp::LinkEvent& event) {
      if (event.kind == pp::amp::LinkEvent::Kind::DialFailed && event.peer_id == h->peer_id_b) {
        failed_to_b.push_back(event);
      }
    });
    node_a.Tick();
    for (int round = 0; round < 20'000 && failed_to_b.empty(); ++round) { // B's runtime is not pumped
      h->clock->Advance(1);
      h->runtime_a->Pump();
      h->runtime_r->Pump();
      h->runtime_a->Tick();
      h->runtime_r->Tick();
    }
    ASSERT_FALSE(failed_to_b.empty()) << "the ping's dial to B failed";
    for (const pp::amp::LinkEvent& event : failed_to_b) {
      EXPECT_TRUE(event.proved_addresses_tried.empty()) << event.proved_addresses_tried.front();
    }
  } else if (how == Candidates::PeerGone) {
    ASSERT_EQ(node_a.RoutingTable().CandidateCount(), 1u);
    ASSERT_FALSE(h->runtime_a->PreferredMultiaddr(h->peer_id_b).has_value()) << "no address known for B before";
    node_b.Stop();
    node_a.Tick();
    h->PumpUntil([&]() { return node_a.RoutingTable().CandidateCount() == 0; }, 20'000); // its 5 s answer timeout
    EXPECT_EQ(node_a.RoutingTable().CandidateCount(), 0u) << "not answered as a participant: dropped";
    EXPECT_EQ(node_a.Stats().candidate_pings, 1u);
    EXPECT_FALSE(node_a.RoutingTable().Contains(h->peer_id_b));
    EXPECT_FALSE(h->runtime_a->PreferredMultiaddr(h->peer_id_b).has_value()) << "the hint is nobody's address";
  } else {
    const int bucket = DhtBucketIndex(node_a.RoutingTable().SelfKey(), *DhtKeyOfPeerId(h->peer_id_b));
    const auto candidates = node_a.RoutingTable().CandidatesInBucket(bucket, DhtClocks{}.SteadyMs());
    ASSERT_EQ(candidates.size(), 1u);
    EXPECT_EQ(candidates[0].peer_id, h->peer_id_b);
    EXPECT_EQ(candidates[0].hinted_by, h->peer_id_r) << "by the PeerId R's session proved";
    EXPECT_EQ(node_a.Stats().routing_candidates, 1u);

    node_a.Tick();
    h->PumpUntil([&]() { return node_a.RoutingTable().Contains(h->peer_id_b); }, 4000);
    ASSERT_TRUE(node_a.RoutingTable().Contains(h->peer_id_b)) << "its pong said it takes part";
    EXPECT_EQ(node_a.RoutingTable().Find(h->peer_id_b)->multiaddr, h->ma_b)
        << (old_record ? "where the ping reached it, not the held record's" : "its own record's");
    const DhtOpsStats stats = node_a.Stats();
    EXPECT_EQ(stats.candidate_pings, 1u);
    EXPECT_EQ(stats.candidates_admitted, 1u);
    EXPECT_EQ(stats.routing_candidates, 0u);
    EXPECT_EQ(node_b.Stats().inbound_find_peer, 0u) << "a ping, not a walk";
    EXPECT_EQ(h->runtime_a->PreferredMultiaddr(h->peer_id_b).value_or(""), h->ma_b) << "admitted: its address stays";
  }

  node_a.Stop();
  node_b.Stop();
  node_r.Stop();
}

TEST(AmpDhtProtocolTest, AHintTheWalkDidNotFollowIsPingedIntoTheTable) {
  HintsBecomeCandidates(Candidates::Admitted);
}

TEST(AmpDhtProtocolTest, ACandidateIsAdmittedWhereItsPingReachedItNotWhereAnOldRecordSays) {
  HintsBecomeCandidates(Candidates::HeldRecordIsOld);
}

TEST(AmpDhtProtocolTest, AHostNotTakingPartKeepsNoCandidates) {
  HintsBecomeCandidates(Candidates::NotTakingPart);
}

TEST(AmpDhtProtocolTest, ACandidateNobodyAnswersForIsDroppedAndItsHintLeavesTheDialBook) {
  HintsBecomeCandidates(Candidates::PeerGone);
}

TEST(AmpDhtProtocolTest, AHintsAddressIsRegisteredUnproved) {
  HintsBecomeCandidates(Candidates::PeerSilent);
}

// What a ping learned (docs/DHT.md § 4.2, § 4.2a): only a pong as the peer itself is word from it; a ping this host
// did not send is no word at all.
TEST(AmpDhtProtocolTest, APingIsReadForWhoAnsweredAndWhetherItTakesPart) {
  using Heard = DhtClient::PingHeard;
  const std::string peer = "QmPingedPeer";
  const auto pong = [&](const std::string& as, std::optional<bool> participant) {
    common::Object o;
    o.set("op", "pong");
    o.set("peer_id", as);
    if (participant) {
      o.set("participant", *participant);
    }
    return DhtClient::RpcRoe(o);
  };
  const auto failed = [](DhtClient::Err code) { return DhtClient::RpcRoe(DhtClient::Failure::Of(code, "test")); };
  EXPECT_EQ(DhtClient::PingHeardOf(pong(peer, true), peer), Heard::Participant);
  EXPECT_EQ(DhtClient::PingHeardOf(pong(peer, false), peer), Heard::NotAParticipant);
  EXPECT_EQ(DhtClient::PingHeardOf(pong(peer, std::nullopt), peer), Heard::NotAParticipant);
  EXPECT_EQ(DhtClient::PingHeardOf(pong("QmSomeoneElse", true), peer), Heard::Gone);
  common::Object other;
  other.set("op", "find_peer_result");
  other.set("peer_id", peer);
  EXPECT_EQ(DhtClient::PingHeardOf(DhtClient::RpcRoe(other), peer), Heard::Gone);
  EXPECT_EQ(DhtClient::PingHeardOf(failed(DhtClient::Err::ConcurrencyLimit), peer), Heard::NotSent);
  EXPECT_EQ(DhtClient::PingHeardOf(failed(DhtClient::Err::NotStarted), peer), Heard::NotSent);
  EXPECT_EQ(DhtClient::PingHeardOf(failed(DhtClient::Err::Timeout), peer), Heard::Gone);
  EXPECT_EQ(DhtClient::PingHeardOf(failed(DhtClient::Err::LinkFailed), peer), Heard::Gone);
}

// A lookup follows closer_peers over the wire: R does not have the target but knows B, so A asks B
// too (dialling it at the hinted address) — and then has B in its own table. A miss is not
// repeated within the negative-cache window.
TEST(AmpDhtProtocolTest, ALookupFollowsCloserPeersAndCachesTheMiss) {
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_r, h->ma_r)));
  ASSERT_TRUE(static_cast<bool>(h->runtime_b->RegisterEndpoint(h->peer_id_r, h->ma_r)));

  AmpDhtProtocol node_a(*h->runtime_a);
  AmpDhtProtocol node_r(*h->runtime_r);
  AmpDhtProtocol node_b(*h->runtime_b);
  const auto configure = [](AmpDhtProtocol& node, const std::string& peer_id, const std::string& ma,
                            const pp::amp::MshIdentity& id, std::vector<std::string> query_peers) {
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = peer_id;
    cfg.listen_multiaddrs = {ma};
    cfg.device_signing_secret = id.ml_dsa_secret_key;
    cfg.device_signing_public = id.ml_dsa_public_key;
    cfg.query_peer_keys = std::move(query_peers);
    cfg.participate = true;
    node.Configure(cfg);
    node.Start();
  };
  configure(node_r, h->peer_id_r, h->ma_r, h->relay, {});
  configure(node_a, h->peer_id_a, h->ma_a, h->alice, {h->peer_id_r});
  configure(node_b, h->peer_id_b, h->ma_b, h->bob, {h->peer_id_r});
  h->PumpUntil(
      [&]() {
        return node_r.RoutingTable().Contains(h->peer_id_a) && node_r.RoutingTable().Contains(h->peer_id_b) &&
               node_a.RoutingTable().Contains(h->peer_id_r);
      },
      4000);
  ASSERT_TRUE(node_r.RoutingTable().Contains(h->peer_id_b));
  ASSERT_FALSE(node_a.RoutingTable().Contains(h->peer_id_b));

  const std::string nobody = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";
  const auto find = [&](const std::string& target) {
    SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
    node_a.FindPeer(target, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
    h->PumpUntil([&]() { return wait.IsSettled(); }, 4000);
    return wait.Wait(std::chrono::seconds(5),
                     AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::Timeout, "find_peer timed out"));
  };
  auto missed = find(nobody);
  ASSERT_FALSE(static_cast<bool>(missed));
  EXPECT_EQ(missed.error().GetCode(), AmpDhtProtocol::Err::NotFound) << missed.error().message;
  EXPECT_TRUE(node_a.RoutingTable().Contains(h->peer_id_b)) << "asked B from R's hint, and B answered";

  const uint64_t issued = node_a.Stats().find_peer_issued;
  auto again = find(nobody);
  ASSERT_FALSE(static_cast<bool>(again));
  EXPECT_EQ(again.error().GetCode(), AmpDhtProtocol::Err::NotFound);
  EXPECT_EQ(node_a.Stats().find_peer_issued, issued) << "the miss is cached: nothing asked";

  node_a.Stop();
  node_b.Stop();
  node_r.Stop();
}

// A peer the host's own walk asked at a hint's address, that answered and that the table does not take (it says it
// does not take part) and is not the target: when the ask ends, the dial book is put back as the ask found it, so
// the hint's address leaves it (docs/DHT.md § 4.2, docs/PEER_REACH.md § 4.2b).
TEST(AmpDhtProtocolTest, AnAnsweringHintTheTableDoesNotTakeLeavesTheDialBook) {
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_r, h->ma_r)));
  ASSERT_TRUE(static_cast<bool>(h->runtime_b->RegisterEndpoint(h->peer_id_r, h->ma_r)));

  AmpDhtProtocol node_a(*h->runtime_a);
  AmpDhtProtocol node_r(*h->runtime_r);
  AmpDhtProtocol node_b(*h->runtime_b);
  const auto config = [](const std::string& peer_id, const std::string& ma, const pp::amp::MshIdentity& id,
                         std::vector<std::string> query_peers) {
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = peer_id;
    cfg.listen_multiaddrs = {ma};
    cfg.device_signing_secret = id.ml_dsa_secret_key;
    cfg.device_signing_public = id.ml_dsa_public_key;
    cfg.query_peer_keys = std::move(query_peers);
    cfg.participate = true;
    return cfg;
  };
  node_r.Configure(config(h->peer_id_r, h->ma_r, h->relay, {}));
  node_r.Start();
  AmpDhtProtocolConfig cfg_b = config(h->peer_id_b, h->ma_b, h->bob, {h->peer_id_r});
  node_b.Configure(cfg_b);
  node_b.Start();
  h->PumpUntil([&]() { return node_r.RoutingTable().Contains(h->peer_id_b); }, 4000);
  ASSERT_TRUE(node_r.RoutingTable().Contains(h->peer_id_b));
  cfg_b.participate = false; // still answers a walk, as one not taking part
  node_b.Configure(cfg_b);
  node_a.Configure(config(h->peer_id_a, h->ma_a, h->alice, {h->peer_id_r}));
  node_a.Start();
  h->PumpUntil([&]() { return false; }, 1000); // its publish walk ends, B asked at R's hint
  ASSERT_TRUE(node_a.RoutingTable().Contains(h->peer_id_r));
  const uint64_t b_asked = node_b.Stats().inbound_find_peer;
  ASSERT_FALSE(h->runtime_a->PreferredMultiaddr(h->peer_id_b).has_value()) << "put back after the publish walk";

  const std::string nobody = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";
  SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
  node_a.FindPeer(nobody, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
  h->PumpUntil([&]() { return wait.IsSettled(); }, 4000);
  ASSERT_TRUE(wait.IsSettled());
  ASSERT_GT(node_b.Stats().inbound_find_peer, b_asked) << "B was asked at R's hint, and answered";
  EXPECT_FALSE(node_a.RoutingTable().FindKnown(h->peer_id_b).has_value()) << "not taking part: not in the table";
  EXPECT_FALSE(h->runtime_a->PreferredMultiaddr(h->peer_id_b).has_value()) << "put back: the hint is nobody's word";

  // The walk for B itself after a miss: R's record is no newer than the one A found, so B is asked at R's hint, and
  // answers. That address stays: B is the walk's target, and the record A holds names it.
  const auto find = [&](bool after_miss) {
    SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
    auto settle = [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); };
    after_miss ? node_a.FindPeerAfterMiss(h->peer_id_b, settle) : node_a.FindPeer(h->peer_id_b, settle);
    h->PumpUntil([&]() { return wait.IsSettled(); }, 4000);
    return wait.IsSettled();
  };
  ASSERT_TRUE(find(/*after_miss=*/false));
  const uint64_t asked_before = node_b.Stats().inbound_find_peer;
  ASSERT_TRUE(find(/*after_miss=*/true));
  ASSERT_GT(node_b.Stats().inbound_find_peer, asked_before) << "B was asked for itself";
  EXPECT_EQ(h->runtime_a->PreferredMultiaddr(h->peer_id_b).value_or(""), h->ma_b) << "the target's address stays";

  node_a.Stop();
  node_b.Stop();
  node_r.Stop();
}

// The host's own walk for its target, a peer that does not take part (it answers, the table does not take it) and
// whose record names another of its addresses than the one it is asked at: the address it answered at stays, as the
// walk's target's (docs/DHT.md § 4.2).
TEST(AmpDhtProtocolTest, AnAnsweringTargetStaysWhereItAnsweredThoughItsRecordNamesElsewhere) {
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_r, h->ma_r)));
  ASSERT_TRUE(static_cast<bool>(h->runtime_b->RegisterEndpoint(h->peer_id_r, h->ma_r)));
  auto elsewhere = pp::amp::FormatAdpMultiaddr(pp::adp::IpEndpoint::V4(10, 0, 0, 9, 2999), h->peer_id_b);
  ASSERT_TRUE(static_cast<bool>(elsewhere));

  AmpDhtProtocol node_a(*h->runtime_a);
  AmpDhtProtocol node_r(*h->runtime_r);
  // B steps by the harness's time, so its next publish falls due as that time goes.
  AmpDhtProtocol node_b(*h->runtime_b, {}, DhtClocks{.steady_ms = [clock = h->clock] { return clock->NowMs(); }});
  const auto config = [](const std::string& peer_id, const std::string& ma, const pp::amp::MshIdentity& id,
                         std::vector<std::string> query_peers) {
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = peer_id;
    cfg.listen_multiaddrs = {ma};
    cfg.device_signing_secret = id.ml_dsa_secret_key;
    cfg.device_signing_public = id.ml_dsa_public_key;
    cfg.query_peer_keys = std::move(query_peers);
    cfg.participate = true;
    return cfg;
  };
  node_r.Configure(config(h->peer_id_r, h->ma_r, h->relay, {}));
  node_r.Start();
  AmpDhtProtocolConfig cfg_b = config(h->peer_id_b, h->ma_b, h->bob, {h->peer_id_r});
  node_b.Configure(cfg_b);
  node_b.Start();
  h->PumpUntil([&]() { return node_r.RoutingTable().Contains(h->peer_id_b); }, 4000);
  ASSERT_TRUE(node_r.RoutingTable().Contains(h->peer_id_b));
  // It says it is elsewhere now: its next record names only that address.
  cfg_b.listen_multiaddrs = {*elsewhere};
  node_b.Configure(cfg_b);
  const auto r_holds_elsewhere = [&]() {
    const std::optional<PeerRoutingRecord> held = node_r.LocalRecord(h->peer_id_b);
    return held && held->multiaddrs == std::vector<std::string>{*elsewhere};
  };
  for (int i = 0; i < 20 && !r_holds_elsewhere(); ++i) {
    h->runtime_b->IoExecutor()->RunAndWait([&] { node_b.Tick(); }); // its step, on its io lane
    h->PumpUntil(r_holds_elsewhere, 500);
  }
  ASSERT_EQ(node_r.LocalRecord(h->peer_id_b).value_or(PeerRoutingRecord{}).multiaddrs,
            std::vector<std::string>{*elsewhere});
  cfg_b.participate = false; // still answers a walk, as one not taking part
  node_b.Configure(cfg_b);
  node_a.Configure(config(h->peer_id_a, h->ma_a, h->alice, {h->peer_id_r}));
  node_a.Start();
  h->PumpUntil([&]() { return false; }, 1000);

  const auto find = [&](bool after_miss) {
    SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
    auto settle = [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); };
    after_miss ? node_a.FindPeerAfterMiss(h->peer_id_b, settle) : node_a.FindPeer(h->peer_id_b, settle);
    h->PumpUntil([&]() { return wait.IsSettled(); }, 4000);
    return wait.IsSettled();
  };
  ASSERT_TRUE(find(/*after_miss=*/false));
  const uint64_t asked_before = node_b.Stats().inbound_find_peer;
  ASSERT_TRUE(find(/*after_miss=*/true));
  ASSERT_GT(node_b.Stats().inbound_find_peer, asked_before) << "B was asked for itself";
  ASSERT_EQ(node_a.LocalRecord(h->peer_id_b).value_or(PeerRoutingRecord{}).multiaddrs,
            std::vector<std::string>{*elsewhere})
      << "the record A holds does not name where B answered";
  ASSERT_FALSE(node_a.RoutingTable().FindKnown(h->peer_id_b).has_value()) << "not taking part: not in the table";
  EXPECT_EQ(h->runtime_a->PreferredMultiaddr(h->peer_id_b).value_or(""), h->ma_b) << "the target's address stays";

  node_a.Stop();
  node_b.Stop();
  node_r.Stop();
}

// A peer the host's own walk asked at a hint's address that does not serve the DHT (any more): the dial there linked,
// the ask is refused. The address the link stands on stays in the dial book (docs/DHT.md § 4.2).
TEST(AmpDhtProtocolTest, AHintWhoseDialLinkedStaysThoughTheAskFailed) {
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_r, h->ma_r)));
  ASSERT_TRUE(static_cast<bool>(h->runtime_b->RegisterEndpoint(h->peer_id_r, h->ma_r)));
  h->runtime_b->SetRefuseUnhandledOpens(true);

  AmpDhtProtocol node_a(*h->runtime_a);
  AmpDhtProtocol node_r(*h->runtime_r);
  AmpDhtProtocol node_b(*h->runtime_b);
  const auto config = [](const std::string& peer_id, const std::string& ma, const pp::amp::MshIdentity& id,
                         std::vector<std::string> query_peers) {
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = peer_id;
    cfg.listen_multiaddrs = {ma};
    cfg.device_signing_secret = id.ml_dsa_secret_key;
    cfg.device_signing_public = id.ml_dsa_public_key;
    cfg.query_peer_keys = std::move(query_peers);
    cfg.participate = true;
    return cfg;
  };
  node_r.Configure(config(h->peer_id_r, h->ma_r, h->relay, {}));
  node_r.Start();
  node_b.Configure(config(h->peer_id_b, h->ma_b, h->bob, {h->peer_id_r}));
  node_b.Start();
  h->PumpUntil([&]() { return node_r.RoutingTable().Contains(h->peer_id_b); }, 4000);
  ASSERT_TRUE(node_r.RoutingTable().Contains(h->peer_id_b));
  node_b.Stop(); // serves no DHT now: its opens are refused
  node_a.Configure(config(h->peer_id_a, h->ma_a, h->alice, {h->peer_id_r}));
  node_a.Start();

  const std::string nobody = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";
  SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
  node_a.FindPeer(nobody, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
  h->PumpUntil([&]() { return wait.IsSettled(); }, 4000);
  ASSERT_TRUE(wait.IsSettled());
  ASSERT_TRUE(h->runtime_a->IsConnected(h->peer_id_b)) << "the dial at R's hint linked";
  EXPECT_EQ(h->runtime_a->PreferredMultiaddr(h->peer_id_b).value_or(""), h->ma_b) << "the link stands on it";

  node_a.Stop();
  node_r.Stop();
}

// A contact that moved (docs/DHT.md § 4.4): A knows B only at an address where nobody answers. B's ask there fails,
// R's hint gives B's address, and B is asked again there: it answers, enters A's table at that address, and is
// dialled there first from then on.
TEST(AmpDhtProtocolTest, AContactThatFailedIsAskedAgainWhereAHintSaysItIs) {
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_r, h->ma_r)));
  ASSERT_TRUE(static_cast<bool>(h->runtime_b->RegisterEndpoint(h->peer_id_r, h->ma_r)));
  pp::adp::IpEndpoint gone = h->addr_b;
  gone.port = static_cast<uint16_t>(gone.port + 1);
  const auto ma_gone = pp::amp::FormatAdpMultiaddr(gone, h->peer_id_b);
  ASSERT_TRUE(static_cast<bool>(ma_gone));
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_b, *ma_gone)));

  AmpDhtProtocol node_a(*h->runtime_a);
  AmpDhtProtocol node_r(*h->runtime_r);
  AmpDhtProtocol node_b(*h->runtime_b);
  const auto configure = [](AmpDhtProtocol& node, const std::string& peer_id, const std::string& ma,
                            const pp::amp::MshIdentity& id, std::vector<std::string> query_peers) {
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = peer_id;
    cfg.listen_multiaddrs = {ma};
    cfg.device_signing_secret = id.ml_dsa_secret_key;
    cfg.device_signing_public = id.ml_dsa_public_key;
    cfg.query_peer_keys = std::move(query_peers);
    cfg.participate = true;
    node.Configure(cfg);
    node.Start();
  };
  configure(node_r, h->peer_id_r, h->ma_r, h->relay, {});
  configure(node_b, h->peer_id_b, h->ma_b, h->bob, {h->peer_id_r});
  h->PumpUntil([&]() { return node_r.RoutingTable().Contains(h->peer_id_b); }, 4000);
  ASSERT_TRUE(node_r.RoutingTable().Contains(h->peer_id_b));
  configure(node_a, h->peer_id_a, h->ma_a, h->alice, {h->peer_id_r, h->peer_id_b});

  const std::string nobody = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";
  SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
  node_a.FindPeer(nobody, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
  h->PumpUntil([&]() { return wait.IsSettled(); }, 30000);
  ASSERT_TRUE(wait.IsSettled());
  auto missed = wait.Wait(std::chrono::seconds(1), AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::Timeout, "unset"));
  ASSERT_FALSE(static_cast<bool>(missed));
  EXPECT_EQ(missed.error().GetCode(), AmpDhtProtocol::Err::NotFound) << missed.error().message;

  ASSERT_TRUE(node_a.RoutingTable().Contains(h->peer_id_b)) << "asked again at R's hint, and B answered";
  EXPECT_EQ(node_a.RoutingTable().Find(h->peer_id_b)->multiaddr, h->ma_b);
  EXPECT_EQ(h->runtime_a->GetLinkSnapshot(h->peer_id_b).multiaddr, h->ma_b) << "dialled first where it answered";

  node_a.Stop();
  node_b.Stop();
  node_r.Stop();
}

// What a host's own lookup found is its own (docs/DHT.md § 8.6): it answers the host's next lookup, and another's
// find_peer gets none of it. A (serving, not taking part) finds R's record at R; B, whose one query peer is A, asks A
// for R and is answered no record.
TEST(AmpDhtProtocolTest, ARecordAHostFoundForItselfIsNotServedToOthers) {
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_r, h->ma_r)));
  ASSERT_TRUE(static_cast<bool>(h->runtime_b->RegisterEndpoint(h->peer_id_a, h->ma_a)));
  h->runtime_a->SetAcceptInbound(true); // A serves B

  AmpDhtProtocol node_r(*h->runtime_r);
  AmpDhtProtocol node_a(*h->runtime_a);
  AmpDhtProtocol node_b(*h->runtime_b);
  const auto config_for = [](const std::string& peer_id, const std::string& ma, const pp::amp::MshIdentity& id,
                             std::vector<std::string> query_peers, bool participate) {
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = peer_id;
    cfg.listen_multiaddrs = {ma};
    cfg.device_signing_secret = id.ml_dsa_secret_key;
    cfg.device_signing_public = id.ml_dsa_public_key;
    cfg.query_peer_keys = std::move(query_peers);
    cfg.participate = participate;
    return cfg;
  };
  node_r.Configure(config_for(h->peer_id_r, h->ma_r, h->relay, {}, true));
  node_a.Configure(config_for(h->peer_id_a, h->ma_a, h->alice, {h->peer_id_r}, false));
  node_a.SetServing(true);
  node_b.Configure(config_for(h->peer_id_b, h->ma_b, h->bob, {h->peer_id_a}, false));
  node_r.Start();
  node_a.Start();
  node_b.Start();
  node_r.Tick(); // its self record

  const auto find = [&](AmpDhtProtocol& node, const std::string& target) {
    SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
    node.FindPeer(target, [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); });
    h->PumpUntil([&]() { return wait.IsSettled(); }, 4000);
    return wait.Wait(std::chrono::seconds(5),
                     AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::Timeout, "find_peer timed out"));
  };
  auto found = find(node_a, h->peer_id_r);
  ASSERT_TRUE(static_cast<bool>(found)) << found.error().message;
  EXPECT_FALSE(found->from_cache);
  EXPECT_EQ(node_a.Stats().found_records, 1u);
  EXPECT_EQ(node_a.Stats().cached_records, 1u) << "found, not stored";
  ASSERT_TRUE(node_a.LocalRecord(h->peer_id_r).has_value());
  ASSERT_EQ(node_a.SnapshotRecords().size(), 1u);

  auto again = find(node_a, h->peer_id_r);
  ASSERT_TRUE(static_cast<bool>(again)) << again.error().message;
  EXPECT_TRUE(again->from_cache) << "the host's own next lookup is answered from what it found";

  const uint64_t served_before = node_a.Stats().inbound_find_peer;
  auto asked = find(node_b, h->peer_id_r);
  ASSERT_FALSE(static_cast<bool>(asked)) << "A answered B with what it found for itself";
  EXPECT_EQ(asked.error().GetCode(), AmpDhtProtocol::Err::NotFound) << asked.error().message;
  EXPECT_GT(node_a.Stats().inbound_find_peer, served_before) << "A was asked and answered";

  // R's record STOREd at A too, at an older seq: A holds it in both parts and uses the newer, counted once.
  const int64_t found_seq = node_a.LocalRecord(h->peer_id_r)->seq;
  PeerRoutingRecord older;
  older.peer_id = h->peer_id_r;
  older.seq = found_seq - 1;
  older.ttl_seconds = 3600;
  older.issued_at = static_cast<int64_t>(std::time(nullptr));
  older.multiaddrs = {h->ma_r};
  auto signed_older = SignPeerRoutingRecord(older, h->relay.ml_dsa_secret_key);
  ASSERT_TRUE(static_cast<bool>(signed_older)) << signed_older.error().message;
  signed_older->public_key_b64 = PeerRoutingPublicKeyB64(h->relay.ml_dsa_public_key).valueOr("");
  common::Object store;
  store.set("op", "store");
  store.set("req_id", "s");
  store.set("version", int64_t{1});
  store.set("record", PeerRoutingRecordToObject(*signed_older));
  ASSERT_TRUE(static_cast<bool>(h->runtime_r->RegisterEndpoint(h->peer_id_a, h->ma_a)));
  const test::RawJsonReplies stored = test::RawJsonExchange(*h->runtime_r, [&h] { h->PumpAll(); }, h->peer_id_a,
                                                            kDhtProtocolId, {common::DumpJson(store)});
  ASSERT_EQ(stored.frames.size(), 1u);
  const auto stored_answer = common::TryParseObject(stored.frames.front());
  ASSERT_TRUE(stored_answer && stored_answer->getIf<bool>("ok").value_or(false)) << stored.frames.front();
  EXPECT_EQ(node_a.LocalRecord(h->peer_id_r)->seq, found_seq) << "the found record is newer";
  ASSERT_EQ(node_a.SnapshotRecords().size(), 1u);
  EXPECT_EQ(node_a.SnapshotRecords().front().seq, found_seq);
  EXPECT_EQ(node_a.Stats().found_records, 1u);
  EXPECT_EQ(node_a.Stats().cached_records, 1u) << "one PeerId, held in both parts";

  // B's record STOREd at A by B: stored only, so A holds two PeerIds and found one.
  PeerRoutingRecord bobs;
  bobs.peer_id = h->peer_id_b;
  bobs.seq = 1;
  bobs.ttl_seconds = 3600;
  bobs.issued_at = static_cast<int64_t>(std::time(nullptr));
  bobs.multiaddrs = {h->ma_b};
  auto signed_bobs = SignPeerRoutingRecord(bobs, h->bob.ml_dsa_secret_key);
  ASSERT_TRUE(static_cast<bool>(signed_bobs)) << signed_bobs.error().message;
  signed_bobs->public_key_b64 = PeerRoutingPublicKeyB64(h->bob.ml_dsa_public_key).valueOr("");
  store.set("req_id", "s2");
  store.set("record", PeerRoutingRecordToObject(*signed_bobs));
  ASSERT_TRUE(static_cast<bool>(h->runtime_b->RegisterEndpoint(h->peer_id_a, h->ma_a)));
  const test::RawJsonReplies stored_bobs = test::RawJsonExchange(*h->runtime_b, [&h] { h->PumpAll(); }, h->peer_id_a,
                                                                 kDhtProtocolId, {common::DumpJson(store)});
  ASSERT_EQ(stored_bobs.frames.size(), 1u);
  const auto bobs_answer = common::TryParseObject(stored_bobs.frames.front());
  ASSERT_TRUE(bobs_answer && bobs_answer->getIf<bool>("ok").value_or(false)) << stored_bobs.frames.front();
  EXPECT_EQ(node_a.Stats().found_records, 1u) << "B's record is stored, not found";
  EXPECT_EQ(node_a.Stats().cached_records, 2u) << "R's in both parts once, and B's";

  node_b.Stop();
  node_a.Stop();
  node_r.Stop();
}

// Publishing (docs/DHT.md § 4.5): B stores its record at the closest nodes a walk to its key
// finds — A too, though A is not B's query peer and never looked B up. A closed gate publishes
// nothing; new addresses publish again at once.
TEST(AmpDhtProtocolTest, ARecordIsPublishedAtTheClosestBehindTheGate) {
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  h->runtime_a->SetAcceptInbound(true); // A takes part: it is dialled at its published address
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_r, h->ma_r)));
  ASSERT_TRUE(static_cast<bool>(h->runtime_b->RegisterEndpoint(h->peer_id_r, h->ma_r)));

  AmpDhtProtocol node_a(*h->runtime_a);
  AmpDhtProtocol node_r(*h->runtime_r);
  // B's schedule runs on the harness's virtual clock (CS028): the test steps it past the gate check, never sleeps.
  AmpDhtProtocol node_b(*h->runtime_b, {}, DhtClocks{.steady_ms = [clock = h->clock] { return clock->NowMs(); }});
  const auto config_for = [](const std::string& peer_id, const std::string& ma, const pp::amp::MshIdentity& id,
                             std::vector<std::string> query_peers) {
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = peer_id;
    cfg.listen_multiaddrs = {ma};
    cfg.device_signing_secret = id.ml_dsa_secret_key;
    cfg.device_signing_public = id.ml_dsa_public_key;
    cfg.query_peer_keys = std::move(query_peers);
    cfg.participate = true;
    return cfg;
  };
  node_r.Configure(config_for(h->peer_id_r, h->ma_r, h->relay, {}));
  node_r.Start();
  node_a.Configure(config_for(h->peer_id_a, h->ma_a, h->alice, {h->peer_id_r}));
  node_a.Start();
  h->PumpUntil([&]() { return node_r.RoutingTable().Contains(h->peer_id_a); }, 4000);
  ASSERT_TRUE(node_r.RoutingTable().Contains(h->peer_id_a));

  // B's gate is closed (as if Blocked): nothing goes out.
  std::atomic<bool> open{false};
  std::vector<std::string> b_addrs = {h->ma_b};
  std::mutex b_addrs_mu;
  AmpDhtProtocolConfig cfg_b = config_for(h->peer_id_b, h->ma_b, h->bob, {h->peer_id_r});
  cfg_b.may_publish = [&open]() { return open.load(); };
  cfg_b.current_listen_multiaddrs = [&]() {
    std::lock_guard lock(b_addrs_mu);
    return b_addrs;
  };
  std::vector<std::string> b_relays;
  cfg_b.current_relays = [&]() {
    std::lock_guard lock(b_addrs_mu);
    return b_relays;
  };
  node_b.Configure(cfg_b);
  node_b.Start();
  h->PumpUntil([]() { return false; }, 200);
  EXPECT_EQ(node_b.Stats().self_publishes, 0u);
  EXPECT_FALSE(node_r.LocalRecord(h->peer_id_b).has_value());

  open = true;
  h->clock->Advance(DhtClient::kGateCheckMs + 50);
  node_b.Tick();
  h->PumpUntil(
      [&]() { return node_a.LocalRecord(h->peer_id_b).has_value() && node_r.LocalRecord(h->peer_id_b).has_value(); },
      4000);
  ASSERT_TRUE(node_a.LocalRecord(h->peer_id_b).has_value()) << "stored at A, found by B's walk via R";
  ASSERT_TRUE(node_r.LocalRecord(h->peer_id_b).has_value());
  EXPECT_EQ(node_b.Stats().last_publish_targets, 2u);
  const int64_t first_seq = node_r.LocalRecord(h->peer_id_b)->seq;

  // New addresses: published again without waiting for ttl / 2.
  const std::string moved_to = "/ip4/198.51.100.7/udp/9/adp/2/p2p/" + h->peer_id_b;
  {
    std::lock_guard lock(b_addrs_mu);
    b_addrs = {h->ma_b, moved_to};
  }
  h->clock->Advance(DhtClient::kGateCheckMs + 50);
  node_b.Tick();
  h->PumpUntil([&]() { return node_r.LocalRecord(h->peer_id_b)->seq > first_seq; }, 4000);
  const auto republished = node_r.LocalRecord(h->peer_id_b);
  ASSERT_TRUE(republished.has_value());
  EXPECT_GT(republished->seq, first_seq);
  EXPECT_EQ(republished->multiaddrs.size(), 2u);
  EXPECT_TRUE(PeerRoutingRecordRelays(*republished).empty());

  // Parked (HR005): the relays it names go out at once, in the signed record.
  {
    std::lock_guard lock(b_addrs_mu);
    b_relays = {h->peer_id_r};
  }
  h->clock->Advance(DhtClient::kGateCheckMs + 50);
  node_b.Tick();
  h->PumpUntil([&]() { return node_r.LocalRecord(h->peer_id_b)->seq > republished->seq; }, 4000);
  const auto named = node_r.LocalRecord(h->peer_id_b);
  ASSERT_TRUE(named.has_value());
  EXPECT_GT(named->seq, republished->seq);
  EXPECT_EQ(PeerRoutingRecordRelays(*named), (std::vector<std::string>{h->peer_id_r}));
  EXPECT_NE(named->ext.Find(0x0009), nullptr); // written at the relays' type, and at no other
  EXPECT_EQ(named->ext.Find(0x0001), nullptr);

  // An address configured without /p2p/ is B's own: it goes out under B's PeerId. One that names another peer stays
  // out.
  const std::string bare = "/ip4/198.51.100.8/udp/9/adp/2";
  const std::string own_bare = bare + "/p2p/" + h->peer_id_b;
  {
    std::lock_guard lock(b_addrs_mu);
    b_addrs = {bare, "/ip4/198.51.100.9/udp/9/adp/2/p2p/" + h->peer_id_a};
  }
  h->clock->Advance(DhtClient::kGateCheckMs + 50);
  node_b.Tick();
  h->PumpUntil([&]() { return node_r.LocalRecord(h->peer_id_b)->seq > named->seq; }, 4000);
  const auto own = node_r.LocalRecord(h->peer_id_b);
  ASSERT_TRUE(own.has_value());
  ASSERT_GT(own->seq, named->seq);
  EXPECT_EQ(own->multiaddrs, (std::vector<std::string>{own_bare}));

  // The same address with and without /p2p/ goes out once.
  {
    std::lock_guard lock(b_addrs_mu);
    b_addrs = {bare, own_bare, h->ma_b};
  }
  h->clock->Advance(DhtClient::kGateCheckMs + 50);
  node_b.Tick();
  h->PumpUntil([&]() { return node_r.LocalRecord(h->peer_id_b)->seq > own->seq; }, 4000);
  const auto once = node_r.LocalRecord(h->peer_id_b);
  ASSERT_TRUE(once.has_value());
  ASSERT_GT(once->seq, own->seq);
  EXPECT_EQ(once->multiaddrs, (std::vector<std::string>{own_bare, h->ma_b}));

  node_a.Stop();
  node_b.Stop();
  node_r.Stop();
}

// A record's seq is the wall time in ms, or one above the last (docs/DHT.md § 4.5): a host that restarts, a fresh
// DhtClient on the same key, signs above what it signed before, so the store takes its new address at once and a
// lookup past the old record finds it. B's wall clock is the test's, at a real time (the others read the system's).
TEST(AmpDhtProtocolTest, ARecordSignedAfterARestartReplacesTheOneBefore) {
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_r, h->ma_r)));
  ASSERT_TRUE(static_cast<bool>(h->runtime_b->RegisterEndpoint(h->peer_id_r, h->ma_r)));

  const int64_t base_ms = static_cast<int64_t>(std::time(nullptr)) * 1000;
  std::atomic<int64_t> wall_ms{base_ms};
  const DhtClocks b_clocks{.wall_ms = [&wall_ms] { return wall_ms.load(); },
                           .steady_ms = [clock = h->clock] { return clock->NowMs(); }};
  std::vector<std::string> b_addrs = {h->ma_b};
  std::mutex b_addrs_mu;
  const auto config_for = [&](const std::string& peer_id, const std::string& ma, const pp::amp::MshIdentity& id,
                              std::vector<std::string> query_peers, const bool participate) {
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = peer_id;
    cfg.listen_multiaddrs = {ma};
    cfg.device_signing_secret = id.ml_dsa_secret_key;
    cfg.device_signing_public = id.ml_dsa_public_key;
    cfg.query_peer_keys = std::move(query_peers);
    cfg.participate = participate;
    return cfg;
  };
  AmpDhtProtocol node_r(*h->runtime_r);
  AmpDhtProtocol node_a(*h->runtime_a); // takes no part: it only looks B up, at R
  node_r.Configure(config_for(h->peer_id_r, h->ma_r, h->relay, {}, true));
  node_r.Start();
  node_a.Configure(config_for(h->peer_id_a, h->ma_a, h->alice, {h->peer_id_r}, false));
  node_a.Start();

  std::optional<AmpDhtProtocol> node_b;
  const auto start_b = [&]() {
    node_b.emplace(*h->runtime_b, AmpDhtProtocol::WorkerPost{}, b_clocks);
    AmpDhtProtocolConfig cfg = config_for(h->peer_id_b, h->ma_b, h->bob, {h->peer_id_r}, true);
    cfg.current_listen_multiaddrs = [&]() {
      std::lock_guard lock(b_addrs_mu);
      return b_addrs;
    };
    node_b->Configure(cfg);
    node_b->Start(); // its first publish
  };
  const auto held_at_r = [&]() { return node_r.LocalRecord(h->peer_id_b).value_or(PeerRoutingRecord{}); };
  const auto at = [&h](const int i) {
    return "/ip4/198.51.100." + std::to_string(i) + "/udp/9/adp/2/p2p/" + h->peer_id_b;
  };
  // B moves to `addrs` and publishes, the wall clock at `wall`.
  const auto publish = [&](std::vector<std::string> addrs, const int64_t wall) {
    {
      std::lock_guard lock(b_addrs_mu);
      b_addrs = std::move(addrs);
    }
    wall_ms = wall;
    h->clock->Advance(DhtClient::kGateCheckMs + 50);
    node_b->Tick();
  };
  const auto find = [&](const bool after_miss) {
    SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait;
    auto done = [&wait](AmpDhtProtocol::FindPeerRoe result) { wait.Finish(std::move(result)); };
    if (after_miss) {
      node_a.FindPeerAfterMiss(h->peer_id_b, done);
    } else {
      node_a.FindPeer(h->peer_id_b, done);
    }
    h->PumpUntil([&]() { return wait.IsSettled(); }, 4000);
    return wait.Wait(std::chrono::seconds(5),
                     AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::Timeout, "find_peer timed out"));
  };

  // The first run: three publishes, the last on a clock set back while it ran.
  start_b();
  h->PumpUntil([&]() { return held_at_r().seq > 0; }, 4000);
  EXPECT_EQ(held_at_r().seq, base_ms) << "the wall time";
  publish({at(1)}, base_ms + 1000);
  h->PumpUntil([&]() { return held_at_r().seq > base_ms; }, 4000);
  EXPECT_EQ(held_at_r().seq, base_ms + 1000);
  publish({at(2)}, base_ms - 4000);
  h->PumpUntil([&]() { return held_at_r().seq > base_ms + 1000; }, 4000);
  EXPECT_EQ(held_at_r().seq, base_ms + 1001) << "the clock is behind the last: one above the last";
  EXPECT_EQ(held_at_r().multiaddrs, (std::vector<std::string>{at(2)}));
  auto before = find(false);
  ASSERT_TRUE(static_cast<bool>(before)) << before.error().message;
  EXPECT_EQ(before->record.seq, base_ms + 1001);

  // A restart: a new protocol on the same key and identity, at another address, the clock moved on.
  node_b->Stop();
  node_b.reset();
  {
    std::lock_guard lock(b_addrs_mu);
    b_addrs = {at(3)};
  }
  wall_ms = base_ms + 3000;
  h->clock->Advance(DhtClient::kGateCheckMs + 50);
  start_b();
  h->PumpUntil([&]() { return held_at_r().multiaddrs == std::vector<std::string>{at(3)}; }, 4000);
  EXPECT_EQ(held_at_r().multiaddrs, (std::vector<std::string>{at(3)})) << "R took the record signed after the restart";
  EXPECT_EQ(held_at_r().seq, base_ms + 3000);

  // A's lookup past the record it holds (as after a dial to it failed) finds the new one.
  auto after = find(true);
  ASSERT_TRUE(static_cast<bool>(after)) << after.error().message;
  EXPECT_FALSE(after->nothing_newer);
  EXPECT_EQ(after->record.multiaddrs, (std::vector<std::string>{at(3)}));
  EXPECT_EQ(node_a.LocalRecord(h->peer_id_b).value_or(PeerRoutingRecord{}).seq, base_ms + 3000);

  node_b->Stop();
  node_a.Stop();
  node_r.Stop();
}

// A record put out before the closest to its key joined reaches them at the next publish, soon after: a lookup ends
// at the closest there are now, not at those there were.
TEST(AmpDhtProtocolTest, ARecordReachesTheClosestThatJoinedAfterItWentOut) {
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  h->runtime_a->SetAcceptInbound(true);
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_r, h->ma_r)));
  ASSERT_TRUE(static_cast<bool>(h->runtime_b->RegisterEndpoint(h->peer_id_r, h->ma_r)));

  AmpDhtProtocol node_a(*h->runtime_a);
  AmpDhtProtocol node_r(*h->runtime_r);
  AmpDhtProtocol node_b(*h->runtime_b, {}, DhtClocks{.steady_ms = [clock = h->clock] { return clock->NowMs(); }});
  const auto config_for = [](const std::string& peer_id, const std::string& ma, const pp::amp::MshIdentity& id,
                             std::vector<std::string> query_peers) {
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = peer_id;
    cfg.listen_multiaddrs = {ma};
    cfg.device_signing_secret = id.ml_dsa_secret_key;
    cfg.device_signing_public = id.ml_dsa_public_key;
    cfg.query_peer_keys = std::move(query_peers);
    cfg.participate = true;
    return cfg;
  };
  // B's clock steps; each step ends in a tick, which also takes up what the last publish asked for.
  const auto step = [&](const int64_t ms) {
    h->clock->Advance(ms);
    h->runtime_b->IoExecutor()->RunAndWait([&] { node_b.Tick(); }); // on the io lane, as Tick is
  };
  constexpr int64_t kFirstMs = int64_t{DhtClient::kPublishSettleFirstSeconds} * 1000;

  node_r.Configure(config_for(h->peer_id_r, h->ma_r, h->relay, {}));
  node_r.Start();
  node_b.Configure(config_for(h->peer_id_b, h->ma_b, h->bob, {h->peer_id_r}));
  node_b.Start();
  step(DhtClient::kGateCheckMs + 50);
  h->PumpUntil([&]() { return node_b.Stats().self_publishes == 1 && node_r.LocalRecord(h->peer_id_b).has_value(); },
               4000);
  ASSERT_EQ(node_b.Stats().self_publishes, 1u);
  EXPECT_EQ(node_b.Stats().last_publish_targets, 1u) << "R alone: nobody else yet";
  EXPECT_EQ(node_b.Stats().publish_settle_seconds, DhtClient::kPublishSettleFirstSeconds) << "a first publish";

  // A joins, closer to B's key than nobody.
  node_a.Configure(config_for(h->peer_id_a, h->ma_a, h->alice, {h->peer_id_r}));
  node_a.Start();
  h->PumpUntil([&]() { return node_r.RoutingTable().Contains(h->peer_id_a); }, 4000);
  ASSERT_TRUE(node_r.RoutingTable().Contains(h->peer_id_a));
  EXPECT_FALSE(node_a.LocalRecord(h->peer_id_b).has_value());

  step(DhtClient::kGateCheckMs + 50);
  h->PumpUntil([]() { return false; }, 100);
  EXPECT_EQ(node_b.Stats().self_publishes, 1u) << "not before the settle wait";

  step(kFirstMs);
  h->PumpUntil([&]() { return node_a.LocalRecord(h->peer_id_b).has_value(); }, 4000);
  ASSERT_TRUE(node_a.LocalRecord(h->peer_id_b).has_value()) << "the next publish reached A, long before ttl / 2";
  h->PumpUntil([&]() { return node_b.Stats().self_publishes == 2; }, 4000);
  EXPECT_EQ(node_b.Stats().last_publish_targets, 2u);
  EXPECT_EQ(node_b.Stats().publish_settle_seconds, 2 * DhtClient::kPublishSettleFirstSeconds)
      << "the closest changed again: once more, later";

  step(DhtClient::kGateCheckMs + 50);
  step(2 * kFirstMs);
  h->PumpUntil([&]() { return node_b.Stats().self_publishes == 3; }, 4000);
  ASSERT_EQ(node_b.Stats().self_publishes, 3u);
  h->PumpUntil([&]() { return node_b.Stats().publish_settle_seconds == 0; }, 1000);
  EXPECT_EQ(node_b.Stats().publish_settle_seconds, 0) << "the same closest: settled";

  step(DhtClient::kGateCheckMs + 50);
  step(4 * kFirstMs);
  h->PumpUntil([]() { return false; }, 100);
  EXPECT_EQ(node_b.Stats().self_publishes, 3u) << "settled: the next is at ttl / 2";

  node_a.Stop();
  node_b.Stop();
  node_r.Stop();
}

// Liveness comes from the reach record (docs/DHT.md D5): a peer it holds down is not dialled for
// a walk nor stored at, and leaves the routing table once its link is down too.
TEST(AmpDhtProtocolTest, PeersTheReachRecordHoldsDownAreSkippedAndDropped) {
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto h = std::move(*created);
  h->runtime_a->SetAcceptInbound(true);
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint(h->peer_id_r, h->ma_r)));
  ASSERT_TRUE(static_cast<bool>(h->runtime_b->RegisterEndpoint(h->peer_id_r, h->ma_r)));

  AmpDhtProtocol node_a(*h->runtime_a);
  AmpDhtProtocol node_r(*h->runtime_r);
  AmpDhtProtocol node_b(*h->runtime_b);
  const auto config_for = [](const std::string& peer_id, const std::string& ma, const pp::amp::MshIdentity& id,
                             std::vector<std::string> query_peers) {
    AmpDhtProtocolConfig cfg;
    cfg.local_peer_id = peer_id;
    cfg.listen_multiaddrs = {ma};
    cfg.device_signing_secret = id.ml_dsa_secret_key;
    cfg.device_signing_public = id.ml_dsa_public_key;
    cfg.query_peer_keys = std::move(query_peers);
    cfg.participate = true;
    return cfg;
  };
  std::atomic<bool> r_holds_a_down{false};
  AmpDhtProtocolConfig cfg_r = config_for(h->peer_id_r, h->ma_r, h->relay, {});
  cfg_r.reach_held_down = [&](const std::string& peer_id) { return r_holds_a_down && peer_id == h->peer_id_a; };
  node_r.Configure(cfg_r);
  node_r.Start();
  node_a.Configure(config_for(h->peer_id_a, h->ma_a, h->alice, {h->peer_id_r}));
  node_a.Start();
  h->PumpUntil([&]() { return node_r.RoutingTable().Contains(h->peer_id_a); }, 4000);
  ASSERT_TRUE(node_r.RoutingTable().Contains(h->peer_id_a));

  // B's record holds A down: R's hint to A is not followed, and A is not stored at.
  AmpDhtProtocolConfig cfg_b = config_for(h->peer_id_b, h->ma_b, h->bob, {h->peer_id_r});
  cfg_b.reach_held_down = [&](const std::string& peer_id) { return peer_id == h->peer_id_a; };
  node_b.Configure(cfg_b);
  node_b.Start();
  h->PumpUntil([&]() { return node_b.Stats().self_publishes > 0 && node_r.LocalRecord(h->peer_id_b).has_value(); },
               4000);
  ASSERT_EQ(node_b.Stats().self_publishes, 1u);
  EXPECT_EQ(node_b.Stats().last_publish_targets, 1u) << "R only";
  h->PumpUntil([]() { return false; }, 200);
  EXPECT_FALSE(node_a.LocalRecord(h->peer_id_b).has_value());
  EXPECT_FALSE(h->runtime_b->IsConnectedToPeerId(h->peer_id_a)) << "never dialled";

  // R: held down but linked — kept; held down and unlinked — dropped.
  r_holds_a_down = true;
  node_r.SweepHeldDown();
  EXPECT_TRUE(node_r.RoutingTable().Contains(h->peer_id_a)) << "its link is up";
  h->runtime_r->RequestDropLink(h->peer_id_a);
  h->PumpUntil([&]() { return !h->runtime_r->IsConnectedToPeerId(h->peer_id_a); }, 4000);
  ASSERT_FALSE(h->runtime_r->IsConnectedToPeerId(h->peer_id_a));
  node_r.SweepHeldDown();
  EXPECT_FALSE(node_r.RoutingTable().Contains(h->peer_id_a));

  node_a.Stop();
  node_b.Stop();
  node_r.Stop();
}

/** Lab acceptance: two participating Nodes discover each other's ADP addrs (no relay HTTP). */
TEST(AmpDhtProtocolTest, MutualDiscoverViaStoreAndWarmFindPeer) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("b", harness->ma_b)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint("a", harness->ma_a)));

  AmpDhtProtocol node_a(*harness->runtime_a);
  AmpDhtProtocol node_b(*harness->runtime_b);

  AmpDhtProtocolConfig cfg_a;
  cfg_a.local_peer_id = harness->peer_id_a;
  cfg_a.listen_multiaddrs = {harness->ma_a};
  cfg_a.device_signing_secret = harness->alice.ml_dsa_secret_key;
  cfg_a.device_signing_public = harness->alice.ml_dsa_public_key;
  cfg_a.query_peer_keys = {"b"};
  cfg_a.participate = true;
  node_a.Configure(cfg_a);

  AmpDhtProtocolConfig cfg_b;
  cfg_b.local_peer_id = harness->peer_id_b;
  cfg_b.listen_multiaddrs = {harness->ma_b};
  cfg_b.device_signing_secret = harness->bob.ml_dsa_secret_key;
  cfg_b.device_signing_public = harness->bob.ml_dsa_public_key;
  cfg_b.query_peer_keys = {"a"};
  cfg_b.participate = true;
  node_b.Configure(cfg_b);

  node_a.Start();
  node_b.Start();

  // Sequential publish + FindPeer (avoids concurrent dual-dial Store/FindPeer races).
  node_a.Tick();
  SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait_a;
  node_a.FindPeer(harness->peer_id_b,
                  [&wait_a](AmpDhtProtocol::FindPeerRoe result) { wait_a.Finish(std::move(result)); });
  harness->PumpUntil([&]() { return wait_a.IsSettled(); }, 2000);
  auto found_b = wait_a.Wait(std::chrono::seconds(5),
                             AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::Timeout, "find_peer A→B timed out"));
  ASSERT_TRUE(static_cast<bool>(found_b)) << found_b.error().message;

  node_b.Tick();
  SettledWait<DhtFindPeerResult, AmpDhtProtocol::Failure> wait_b;
  node_b.FindPeer(harness->peer_id_a,
                  [&wait_b](AmpDhtProtocol::FindPeerRoe result) { wait_b.Finish(std::move(result)); });
  harness->PumpUntil([&]() { return wait_b.IsSettled(); }, 2000);
  auto found_a = wait_b.Wait(std::chrono::seconds(5),
                             AmpDhtProtocol::Failure::Of(AmpDhtProtocol::Err::Timeout, "find_peer B→A timed out"));
  ASSERT_TRUE(static_cast<bool>(found_a)) << found_a.error().message;

  auto a_has_b = node_a.LocalRecord(harness->peer_id_b);
  auto b_has_a = node_b.LocalRecord(harness->peer_id_a);
  ASSERT_TRUE(a_has_b.has_value()) << "node A missing B's DHT record";
  ASSERT_TRUE(b_has_a.has_value()) << "node B missing A's DHT record";
  EXPECT_FALSE(a_has_b->multiaddrs.empty());
  EXPECT_FALSE(b_has_a->multiaddrs.empty());
  EXPECT_NE(a_has_b->multiaddrs.front().find("/adp/"), std::string::npos);
  EXPECT_NE(b_has_a->multiaddrs.front().find("/adp/"), std::string::npos);

  node_a.Stop();
  node_b.Stop();
}

// A participant's warm-up looked up each query peer's own record until found. A seed that serves the DHT without
// publishing itself never has one, so every minute the client dialed the seed again (and the idle link died 20 s
// later). After each miss it now waits longer: 1, 2, 4 … 30 min.
TEST(AmpDhtProtocolTest, AWarmUpMissWaitsLongerEachTime) {
  EXPECT_EQ(DhtClient::NextWarmMissDelayMs(0), DhtClient::kWarmMissFirstMs);
  EXPECT_EQ(DhtClient::NextWarmMissDelayMs(DhtClient::kWarmMissFirstMs), 2 * DhtClient::kWarmMissFirstMs);
  int64_t delay = 0;
  for (int miss = 0; miss < 20; ++miss) {
    delay = DhtClient::NextWarmMissDelayMs(delay);
  }
  EXPECT_EQ(delay, DhtClient::kWarmMissMaxMs);
}

TEST(AmpDhtProtocolTest, WrapLinkFailureMapsCodes) {
  EXPECT_EQ(AmpDhtProtocol::WrapLinkFailure(pp::amp::LinkFailure::Of(pp::amp::LinkErr::DialTimeout, "slow")).GetCode(),
            AmpDhtProtocol::Err::Timeout);
  EXPECT_EQ(
      AmpDhtProtocol::WrapLinkFailure(pp::amp::LinkFailure::Of(pp::amp::LinkErr::ChannelOpenFailed, "mux")).GetCode(),
      AmpDhtProtocol::Err::ChannelFailed);
  const auto wrapped =
      AmpDhtProtocol::WrapLinkFailure(pp::amp::LinkFailure::Of(pp::amp::LinkErr::AssociationNotReady, "not ready"));
  EXPECT_EQ(wrapped.GetCode(), AmpDhtProtocol::Err::LinkFailed);
  EXPECT_NE(wrapped.message.find("[link:"), std::string::npos);
}

// The protocol hears its runtime's link events: B, in A's table (its STORE admitted it) at the address its record
// names on the IP it links in from, links in to A again from another port. A asks B, over that link, for its own
// record, which B's server answers; it is the record A holds already (seq 1). A's dial book names B where the link is,
// so the entry moves there, and the status says so (docs/DHT.md § 4.2b).
TEST(AmpDhtProtocolTest, AnEntryLinkingInIsAskedForItsOwnRecord) {
  auto created = pp::mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  harness->runtime_a->SetAcceptInbound(true);
  ASSERT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint(harness->peer_id_a, harness->ma_a)));

  AmpDhtProtocol a(*harness->runtime_a);
  AmpDhtProtocol b(*harness->runtime_b);
  pp::adp::IpEndpoint named = harness->addr_b; // where B's record says it is: its IP, another port
  named.port = static_cast<uint16_t>(named.port + 1);
  const std::string b_named = pp::amp::FormatAdpMultiaddr(named, harness->peer_id_b).valueOr("");
  ASSERT_FALSE(b_named.empty());
  AmpDhtProtocolConfig a_cfg;
  a_cfg.local_peer_id = harness->peer_id_a;
  a_cfg.listen_multiaddrs = {harness->ma_a};
  a_cfg.device_signing_secret = harness->alice.ml_dsa_secret_key;
  a_cfg.device_signing_public = harness->alice.ml_dsa_public_key;
  a_cfg.participate = true;
  a.Configure(a_cfg);
  AmpDhtProtocolConfig b_cfg;
  b_cfg.local_peer_id = harness->peer_id_b;
  b_cfg.listen_multiaddrs = {b_named};
  b_cfg.device_signing_secret = harness->bob.ml_dsa_secret_key;
  b_cfg.device_signing_public = harness->bob.ml_dsa_public_key;
  b_cfg.participate = true;
  b_cfg.query_peer_keys = {harness->peer_id_a};
  b.Configure(b_cfg);
  a.Start();
  b.Start();

  b.Tick(); // B publishes: its STORE at A admits it to A's table
  harness->PumpUntil([&] { return a.RoutingTable().Contains(harness->peer_id_b); }, 2000);
  ASSERT_TRUE(a.RoutingTable().Contains(harness->peer_id_b));
  ASSERT_EQ(a.RoutingTable().Find(harness->peer_id_b)->multiaddr, b_named);
  harness->PumpUntil([] { return false; }, 100);
  EXPECT_EQ(a.Stats().follow_asks, 0u) << "a link in from a peer the table did not know yet";
  (void)harness->runtime_b->RequestDropLink(harness->peer_id_a);
  harness->PumpUntil([&] { return !harness->runtime_a->IsConnected(harness->peer_id_b); }, 2000);
  ASSERT_FALSE(harness->runtime_a->IsConnected(harness->peer_id_b));

  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint(harness->peer_id_b, harness->ma_b)));
  harness->runtime_b->EnsureAssociation(harness->peer_id_a, [](pp::amp::LinkRoe) {});
  harness->PumpUntil([&] { return a.Stats().follow_moved > 0; }, 2000);
  const DhtOpsStats stats = a.Stats();
  EXPECT_EQ(stats.follow_asks, 1u);
  EXPECT_EQ(stats.follow_moved, 1u) << "to where the link is, which A's dial book names";
  EXPECT_EQ(stats.follow_not_newer, 0u);
  EXPECT_EQ(stats.follow_not_there, 0u);
  EXPECT_EQ(a.RoutingTable().Find(harness->peer_id_b)->multiaddr, harness->ma_b);
  const auto status = common::TryParseObject(a.FormatOpsStatusJson());
  ASSERT_TRUE(status.has_value());
  const common::Object* follow = status->getObject("follow");
  ASSERT_NE(follow, nullptr);
  EXPECT_EQ(follow->getIf<int64_t>("asks").value_or(-1), 1);
  EXPECT_EQ(follow->getIf<int64_t>("moved").value_or(-1), 1);
  EXPECT_EQ(follow->getIf<int64_t>("dropped").value_or(-1), 0);
  EXPECT_EQ(follow->getIf<int64_t>("not_newer").value_or(-1), 0);
  EXPECT_EQ(follow->getIf<int64_t>("not_there").value_or(-1), 0);
  b.Stop();
  a.Stop();
}

} // namespace
} // namespace pp::mesh
