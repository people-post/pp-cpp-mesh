#include "mesh/reachability/punch/PunchLogic.h"

#include "amp/link/AdpMultiaddr.h"
#include "amp/link/LinkEvents.h"
#include "mesh/testing/mesh_triple_harness.h"

#include <gtest/gtest.h>

#include <optional>
#include <unordered_set>

namespace pp::mesh {
namespace {

TEST(PunchLogicTest, ConnectRoundTrip) {
  PunchConnectRequest req;
  req.target_peer_id = "12D3KooWTarget";
  req.addrs = {"/ip4/192.168.1.10/udp/19001/adp/2/p2p/12D3KooWSelf"};
  req.window_ms = 1500;
  req.reason = "cold";

  const std::string json = EncodePunchConnect(req);
  auto root = common::TryParseObject(json);
  ASSERT_TRUE(root.has_value());
  EXPECT_EQ(PunchOp(*root).value_or(""), "connect");
  auto decoded = DecodePunchConnect(*root);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->target_peer_id, req.target_peer_id);
  ASSERT_EQ(decoded->addrs.size(), 1u);
  EXPECT_EQ(decoded->addrs[0], req.addrs[0]);
  EXPECT_EQ(decoded->window_ms, 1500);
}

TEST(PunchLogicTest, SanitizeDropsNonAdpAndCaps) {
  std::vector<std::string> in = {
      "/ip4/1.2.3.4/udp/9/adp/2/p2p/12D3KooWA",
      "/ip4/1.2.3.4/tcp/9",
      "/ip4/1.2.3.4/udp/9/adp/2/p2p/12D3KooWA",
      "not-a-multiaddr",
  };
  for (int i = 0; i < 10; ++i) {
    in.push_back("/ip4/9.9.9." + std::to_string(i) + "/udp/9/adp/2/p2p/12D3KooWB");
  }
  const auto out = SanitizePunchAddrs(in, 8);
  EXPECT_LE(out.size(), 8u);
  for (const std::string& ma : out) {
    EXPECT_NE(ma.find("/adp/2/"), std::string::npos);
  }
}

// A peer's link-local / loopback / unspecified candidates are never dialable from here.
TEST(PunchLogicTest, DialableDropsUndialableHosts) {
  const std::string lan = "/ip4/192.168.1.20/udp/9/adp/2/p2p/12D3KooWA";
  const std::string global_v6 = "/ip6/2001:db8::20/udp/9/adp/2/p2p/12D3KooWA";
  const std::string wildcard = "/ip4/0.0.0.0/udp/9/adp/2/p2p/12D3KooWA";
  const std::vector<std::string> in = {
      "/ip4/169.254.132.227/udp/9/adp/2/p2p/12D3KooWA",
      "/ip6/fe80::1/udp/9/adp/2/p2p/12D3KooWA",
      "/ip4/127.0.0.1/udp/9/adp/2/p2p/12D3KooWA",
      wildcard,
      lan,
      global_v6,
  };
  EXPECT_EQ(DialablePunchAddrs(in), (std::vector<std::string>{lan, global_v6}));
  // The sync list the introducer builds leads with what it observes; a wildcard self-report is fine.
  const std::string observed = "/ip4/198.51.100.7/udp/4242/adp/2/p2p/12D3KooWA";
  EXPECT_EQ(WithObservedPunchAddr(observed, {wildcard}), (std::vector<std::string>{observed}));
  // Wire hygiene alone keeps a wildcard self-report: the introducer supplies the real address.
  EXPECT_EQ(SanitizePunchAddrs({wildcard}), (std::vector<std::string>{wildcard}));
}

// A peer's candidates are judged as addresses, whatever their spelling; a sync's list is read by the same rule.
TEST(PunchLogicTest, DialableJudgesAddressesNotTheirSpelling) {
  const std::string lan = "/ip4/192.168.1.20/udp/9/adp/2/p2p/12D3KooWA";
  const std::vector<std::string> refused = {
      "/ip4/127.0.0.01/udp/9/adp/2/p2p/12D3KooWA",      "/ip4/127.0.0.2/udp/9/adp/2/p2p/12D3KooWA",
      "/ip4/0.0.0.00/udp/9/adp/2/p2p/12D3KooWA",        "/ip6/::0001/udp/9/adp/2/p2p/12D3KooWA",
      "/ip6/0:0:0:0:0:0:0:0/udp/9/adp/2/p2p/12D3KooWA", "/ip6/fE80::1/udp/9/adp/2/p2p/12D3KooWA",
      "/ip6/fe90::1/udp/9/adp/2/p2p/12D3KooWA",         "/ip6/::ffff:127.0.0.1/udp/9/adp/2/p2p/12D3KooWA",
  };
  std::vector<std::string> in = {lan};
  in.insert(in.end(), refused.begin(), refused.end());
  EXPECT_EQ(DialablePunchAddrs(in), (std::vector<std::string>{lan}));

  PunchSync sync;
  sync.epoch_id = "ep-1";
  sync.peer_addrs = in;
  const auto root = common::TryParseObject(EncodePunchSync(sync));
  ASSERT_TRUE(root);
  const auto decoded = DecodePunchSync(*root);
  ASSERT_TRUE(decoded);
  EXPECT_EQ(decoded->peer_addrs, (std::vector<std::string>{lan}));
}

TEST(PunchLogicTest, WindowOpenBounds) {
  EXPECT_TRUE(PunchWindowOpen(1000, 500, 1200));
  EXPECT_FALSE(PunchWindowOpen(1000, 500, 1600));
  EXPECT_FALSE(PunchWindowOpen(1000, 0, 1000));
}

TEST(PunchLogicTest, OfferRoundTrip) {
  PunchOffer offer;
  offer.initiator_peer_id = "12D3KooWInitiator";
  offer.addrs = {"/ip4/10.0.0.1/udp/9/adp/2/p2p/12D3KooWInitiator"};
  offer.epoch_id = "ep-offer";
  offer.window_ms = 1500;
  auto root = common::TryParseObject(EncodePunchOffer(offer));
  ASSERT_TRUE(root);
  auto decoded = DecodePunchOffer(*root);
  ASSERT_TRUE(decoded);
  EXPECT_EQ(decoded->initiator_peer_id, offer.initiator_peer_id);
  EXPECT_EQ(decoded->epoch_id, "ep-offer");
  EXPECT_EQ(decoded->window_ms, 1500);
}

TEST(PunchLogicTest, SyncAndResultRoundTrip) {
  PunchSync sync;
  sync.epoch_id = "ep-1";
  sync.peer_addrs = {"/ip4/10.0.0.2/udp/7/adp/2/p2p/12D3KooWC"};
  sync.window_ms = 2000;
  auto sync_root = common::TryParseObject(EncodePunchSync(sync));
  ASSERT_TRUE(sync_root);
  auto sync_decoded = DecodePunchSync(*sync_root);
  ASSERT_TRUE(sync_decoded);
  EXPECT_EQ(sync_decoded->epoch_id, "ep-1");

  PunchResult result;
  result.epoch_id = "ep-1";
  result.ok = true;
  result.winner_multiaddr = sync.peer_addrs.front();
  auto result_root = common::TryParseObject(EncodePunchResult(result));
  ASSERT_TRUE(result_root);
  auto result_decoded = DecodePunchResult(*result_root);
  ASSERT_TRUE(result_decoded);
  EXPECT_TRUE(result_decoded->ok);
  EXPECT_EQ(result_decoded->winner_multiaddr, result.winner_multiaddr);
}

// A failed result carries its code on the wire; its text is for logs only, and no code is a plain failure.
TEST(PunchLogicTest, AFailedResultCarriesItsCode) {
  PunchResult refused;
  refused.epoch_id = "ep-2";
  refused.refusal = PunchRefusal::TargetUnknown;
  refused.error = "anything at all";
  auto root = common::TryParseObject(EncodePunchResult(refused));
  ASSERT_TRUE(root);
  EXPECT_EQ(root->getString("code").value_or(""), "target_unknown");
  auto decoded = DecodePunchResult(*root);
  ASSERT_TRUE(decoded);
  EXPECT_FALSE(decoded->ok);
  EXPECT_EQ(decoded->refusal, PunchRefusal::TargetUnknown) << "by its code, not its text";

  // The text is the peer's words: decoded as one safe line.
  auto forged = common::TryParseObject(R"({"op":"result","epoch_id":"ep-4","ok":false,"error":"no\r\nWARN forged"})");
  ASSERT_TRUE(forged);
  auto forged_decoded = DecodePunchResult(*forged);
  ASSERT_TRUE(forged_decoded);
  EXPECT_EQ(forged_decoded->error, "no  WARN forged");

  EXPECT_EQ(PunchRefusalFromResult(""), PunchRefusal::Generic) << "text alone says nothing";
  EXPECT_EQ(PunchRefusalFromResult("from_the_future"), PunchRefusal::Generic);
  PunchResult no_code;
  no_code.epoch_id = "ep-3";
  no_code.error = "punch: target declines this initiator";
  auto plain = common::TryParseObject(EncodePunchResult(no_code));
  ASSERT_TRUE(plain);
  auto plain_decoded = DecodePunchResult(*plain);
  ASSERT_TRUE(plain_decoded);
  EXPECT_EQ(plain_decoded->refusal, PunchRefusal::Generic) << "not read from its text";
}

TEST(PunchLogicTest, PickPunchIntroducerPrefersConnectedContact) {
  const std::vector<std::string> contacts = {"contact-a", "contact-b"};
  const std::vector<std::string> seeds = {"seed-1"};
  auto has_endpoint = [](const std::string& id) { return id == "contact-b" || id == "seed-1"; };
  auto is_connected = [](const std::string& id) { return id == "contact-b"; };
  auto picked = PickPunchIntroducer(contacts, seeds, "target", has_endpoint, is_connected);
  ASSERT_TRUE(picked.has_value());
  EXPECT_EQ(*picked, "contact-b");
}

TEST(PunchLogicTest, PickPunchIntroducerFallsBackToSeed) {
  const std::vector<std::string> contacts = {"contact-a"};
  const std::vector<std::string> seeds = {"seed-1"};
  auto has_endpoint = [](const std::string& id) { return id == "seed-1"; };
  auto is_connected = [](const std::string& id) { return id == "seed-1"; };
  auto picked = PickPunchIntroducer(contacts, seeds, "target", has_endpoint, is_connected);
  ASSERT_TRUE(picked.has_value());
  EXPECT_EQ(*picked, "seed-1");
}

TEST(PunchLogicTest, PickPunchIntroducerSkipsExcludedPeer) {
  const std::vector<std::string> contacts = {"peer-x"};
  const std::vector<std::string> seeds = {};
  auto has_endpoint = [](const std::string&) { return true; };
  auto is_connected = [](const std::string&) { return true; };
  auto picked = PickPunchIntroducer(contacts, seeds, "peer-x", has_endpoint, is_connected);
  EXPECT_FALSE(picked.has_value());
}

TEST(PunchLogicTest, PickPunchIntroducerSkipsAlsoExclude) {
  const std::vector<std::string> contacts = {"contact-a", "contact-b"};
  const std::vector<std::string> seeds = {"seed-1"};
  auto has_endpoint = [](const std::string&) { return true; };
  auto is_connected = [](const std::string&) { return true; };
  auto picked = PickPunchIntroducer(contacts, seeds, "target", has_endpoint, is_connected,
                                    std::unordered_set<std::string>{"contact-a"});
  ASSERT_TRUE(picked.has_value());
  EXPECT_EQ(*picked, "contact-b");
}

// The introducer leads each side's candidates with the endpoint it observes for the peer (its
// NAT mapping) — a peer behind NAT rarely knows that address itself.
TEST(PunchLogicTest, ObservedEndpointLeadsTheCandidates) {
  const std::string priv = "/ip4/10.0.1.5/udp/4001/adp/2/p2p/QmA";
  const std::string observed = "/ip4/203.0.113.9/udp/4001/adp/2/p2p/QmA";
  EXPECT_EQ(WithObservedPunchAddr(observed, {priv}), (std::vector<std::string>{observed, priv}));
  EXPECT_EQ(WithObservedPunchAddr(observed, {observed, priv}), (std::vector<std::string>{observed, priv}))
      << "no duplicate when the peer already knew it";
  EXPECT_EQ(WithObservedPunchAddr(std::nullopt, {priv}), (std::vector<std::string>{priv}));
  EXPECT_EQ(WithObservedPunchAddr(std::string("not a multiaddr"), {priv}), (std::vector<std::string>{priv}));
}

} // namespace
} // namespace pp::mesh

namespace pp::mesh {
namespace {

// A peer names the burst window; it stays bounded whatever it names.
TEST(PunchLogicWindowTest, TheBurstWindowIsBounded) {
  common::Object root;
  root.set("op", "sync");
  root.set("epoch_id", "e1");
  EXPECT_EQ(DecodePunchSync(root)->window_ms, 2000) << "absent: the default";
  root.set("window_ms", int64_t{3000});
  EXPECT_EQ(DecodePunchSync(root)->window_ms, 3000);
  root.set("window_ms", int64_t{86'400'000});
  EXPECT_EQ(DecodePunchSync(root)->window_ms, static_cast<int>(kPunchMaxWindowMs));
}

// Publishing a punch winner registers it again and puts back the preferred address the book held: unproved, both
// (docs/PEER_REACH.md § 4.2a). An address the DHT registered unproved stays so: a dial to it that fails tried no proved
// address.
TEST(PunchLogicTest, PublishingAWinnerProvesNoAddress) {
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& h = **created;
  pp::adp::IpEndpoint dead = h.addr_b;
  dead.port = static_cast<uint16_t>(dead.port + 1);
  const std::string named = *pp::amp::FormatAdpMultiaddr(dead, h.peer_id_b); // nobody there
  ASSERT_TRUE(static_cast<bool>(h.runtime_a->RegisterEndpoint(h.peer_id_b, named, pp::amp::AddressProof::Unproven)));
  PublishPunchWinnerAddrs(*h.runtime_a, h.peer_id_b, named);

  std::vector<pp::amp::LinkEvent> failed;
  (void)h.runtime_a->AddLinkEventListener([&](const pp::amp::LinkEvent& event) {
    if (event.kind == pp::amp::LinkEvent::Kind::DialFailed && event.peer_id == h.peer_id_b) {
      failed.push_back(event);
    }
  });
  bool done = false;
  h.runtime_a->EnsureAssociation(h.peer_id_b, [&](pp::amp::LinkRoe) { done = true; });
  h.PumpUntil([&] { return done && !failed.empty(); }, 20'000);
  ASSERT_FALSE(failed.empty()) << "the dial failed";
  EXPECT_TRUE(failed.front().proved_addresses_tried.empty()) << failed.front().proved_addresses_tried.front();
}

// A punch books its own peer alone (docs/PEER_REACH.md § 4.2b): a winner that names another peer (an introducer's
// result can name any) books neither that peer's key nor the address under the punch's peer.
TEST(PunchLogicTest, AWinnerNamingAnotherPeerBooksNothing) {
  auto created = pp::mesh::test::AmpMeshTripleHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto& h = **created;
  const std::string other = "QmYyQSo1c1Ym7orWxLYvCrM2EmxFTANf8wXmmE7DWjhx5N";
  const std::string named_other = *pp::amp::FormatAdpMultiaddr(h.addr_b, other);
  const std::optional<std::string> before = h.runtime_a->PreferredMultiaddr(h.peer_id_b);

  PublishPunchWinnerAddrs(*h.runtime_a, h.peer_id_b, named_other);
  EXPECT_FALSE(h.runtime_a->GetLinkSnapshot(other).has_endpoint);
  EXPECT_EQ(h.runtime_a->PreferredMultiaddr(h.peer_id_b), before);

  PublishPunchWinnerAddrs(*h.runtime_a, "", named_other);
  EXPECT_FALSE(h.runtime_a->GetLinkSnapshot(other).has_endpoint) << "no punch peer: nothing";
}
} // namespace
} // namespace pp::mesh
