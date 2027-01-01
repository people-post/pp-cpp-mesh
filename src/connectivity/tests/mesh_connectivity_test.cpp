#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/connectivity/MeshMediaRelay.h"
#include "common/Logger.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
namespace pp::mesh {
namespace {

constexpr const char* kPeer = "12D3KooWPeerListenBook";

std::string Ma(const std::string& host, int port) {
  return "/ip4/" + host + "/udp/" + std::to_string(port) + "/adp/2/p2p/" + kPeer;
}

// Without a mesh (no dial registry): the listen book still ranks and merges, the best dialable
// addr's PeerId comes back (calls learn account ↔ PeerId from it), and each addr goes to the
// delivery plane worst → best so the best one ends Preferred.
TEST(MeshConnectivityTest, ListenBookMergesAndRegistersDirectEndpointsWithoutADialRegistry) {
  MeshConnectivity connectivity;
  std::vector<std::pair<std::string, std::string>> registered;
  MeshConnectivityDeps deps;
  deps.register_direct_endpoint = [&](const std::string& key, const std::string& ma) {
    registered.emplace_back(key, ma);
  };
  connectivity.SetDeps(std::move(deps));

  const std::string pub = Ma("203.0.113.7", 4001);
  // No runtime here: the owner step runs inline.
  std::string peer_id;
  connectivity.RegisterPeerListenMultiaddrs("account:bob", {pub}, [&peer_id](const std::string& id) { peer_id = id; });
  EXPECT_EQ(peer_id, kPeer);
  ASSERT_FALSE(registered.empty());
  EXPECT_EQ(registered.back().second, pub);
  EXPECT_EQ(connectivity.PeerListenBook()->at("account:bob"), std::vector<std::string>{pub});

  const std::string second = Ma("198.51.100.9", 4002);
  connectivity.RegisterPeerListenMultiaddrs("account:bob", {pub, second});
  const auto book = connectivity.PeerListenBook()->at("account:bob");
  EXPECT_EQ(book.size(), 2u) << "merged without duplicates";
}

TEST(MeshConnectivityTest, EmptyInputsRegisterNothing) {
  MeshConnectivity connectivity;
  std::string peer_id = "unset";
  connectivity.RegisterPeerListenMultiaddrs("", {Ma("203.0.113.7", 4001)},
                                            [&peer_id](const std::string& id) { peer_id = id; });
  EXPECT_TRUE(peer_id.empty());
  peer_id = "unset";
  connectivity.RegisterPeerListenMultiaddrs("account:bob", {}, [&peer_id](const std::string& id) { peer_id = id; });
  EXPECT_TRUE(peer_id.empty());
  EXPECT_TRUE(connectivity.PeerListenBook()->empty());
}

// The undialable LAN ranges (link-local 169.254.0.0/16, 192.168.122.0/24) are judged by the address as parsed: every
// spelling, and an IPv4 address carried in IPv6 (::ffff:a.b.c.d), is not dialled.
TEST(MeshConnectivityTest, AnUndialableLanAddressIsNotDialledInAnySpelling) {
  const auto ma6 = [](const std::string& host) { return "/ip6/" + host + "/udp/4001/adp/2/p2p/" + kPeer; };
  for (const std::string host : {"::ffff:192.168.122.5", "::ffff:169.254.1.1", "::FFFF:169.254.1.1",
                                 "0:0:0:0:0:ffff:192.168.122.5", "::ffff:c0a8:7a05", "::ffff:a9fe:101"}) {
    MeshConnectivity connectivity;
    std::string peer_id = "unset";
    connectivity.RegisterPeerListenMultiaddrs("account:bob", {ma6(host)},
                                              [&peer_id](const std::string& id) { peer_id = id; });
    EXPECT_TRUE(peer_id.empty()) << host << ": none was dialable";
  }
  for (const std::string& ma :
       {ma6("::ffff:203.0.113.7"), ma6("::ffff:192.168.121.5"), ma6("2001:db8::ffff:a9fe:101"), ma6("a9fe::1"),
        ma6("c0a8:7a00::1"), Ma("192.168.121.5", 4001), Ma("169.253.1.1", 4001), Ma("10.0.122.1", 4001)}) {
    MeshConnectivity connectivity;
    std::string peer_id;
    connectivity.RegisterPeerListenMultiaddrs("account:bob", {ma}, [&peer_id](const std::string& id) { peer_id = id; });
    EXPECT_EQ(peer_id, kPeer) << ma << ": dialable";
  }
  // An address the dial book does not parse (another wire version, not ADP) in those ranges is skipped too.
  for (const std::string& ma : {std::string("/ip4/169.254.1.1/udp/4001/adp/9/p2p/") + kPeer,
                                std::string("/ip4/192.168.122.5/tcp/4001/p2p/") + kPeer}) {
    MeshConnectivity connectivity;
    std::string peer_id = "unset";
    connectivity.RegisterPeerListenMultiaddrs("account:bob", {ma}, [&peer_id](const std::string& id) { peer_id = id; });
    EXPECT_TRUE(peer_id.empty()) << ma << ": none was dialable";
  }
  for (const std::string host : {"169.254.075.55", "192.168.122.001"}) {
    MeshConnectivity connectivity;
    std::string peer_id = "unset";
    connectivity.RegisterPeerListenMultiaddrs("account:bob", {Ma(host, 4001)},
                                              [&peer_id](const std::string& id) { peer_id = id; });
    EXPECT_TRUE(peer_id.empty()) << host << ": none was dialable";
  }
}

// A key's entry keeps the newest kMaxListenAddressesPerKey addresses it was told, oldest first; an address said again
// moves to the newest end.
TEST(MeshConnectivityTest, TheListenBookKeepsAKeysNewestAddresses) {
  MeshConnectivity connectivity;
  constexpr size_t kCap = MeshConnectivity::kMaxListenAddressesPerKey;
  std::vector<std::string> said;
  for (size_t i = 0; i < kCap + 4; ++i) {
    said.push_back(Ma("203.0.113.7", 4000 + static_cast<int>(i)));
    connectivity.RegisterPeerListenMultiaddrs("account:bob", {said.back()});
  }
  const std::vector<std::string> newest(said.end() - static_cast<std::ptrdiff_t>(kCap), said.end());
  EXPECT_EQ(connectivity.PeerListenBook()->at("account:bob"), newest) << "the newest, oldest first";

  connectivity.RegisterPeerListenMultiaddrs("account:bob", {newest.front()});
  const std::vector<std::string> book = connectivity.PeerListenBook()->at("account:bob");
  ASSERT_EQ(book.size(), kCap);
  EXPECT_EQ(book.back(), newest.front()) << "said again: now the newest";
  EXPECT_EQ(book.front(), newest[1]);
}

// One registration adds at most kMaxListenAddressesPerKey addresses, dialable or not: the best ranked of them.
TEST(MeshConnectivityTest, OneRegistrationAddsItsBestRankedUpToTheCap) {
  MeshConnectivity connectivity;
  std::vector<std::string> told;
  for (int i = 0; i < 36; ++i) {
    told.push_back(Ma("169.254.7." + std::to_string(1 + i), 4001)); // link-local: never dialled
  }
  std::vector<std::string> public_ones;
  for (int i = 0; i < 4; ++i) {
    public_ones.push_back(Ma("203.0.113.7", 5001 + i));
    told.push_back(public_ones.back());
  }
  std::string peer_id;
  connectivity.RegisterPeerListenMultiaddrs("account:bob", told, [&peer_id](const std::string& id) { peer_id = id; });
  EXPECT_EQ(peer_id, kPeer);
  const std::vector<std::string> book = connectivity.PeerListenBook()->at("account:bob");
  EXPECT_EQ(book.size(), MeshConnectivity::kMaxListenAddressesPerKey);
  for (const std::string& ma : public_ones) {
    EXPECT_NE(std::find(book.begin(), book.end(), ma), book.end()) << "a public address ranked out: " << ma;
  }
}

// Past the cap the oldest go, and of one registration's addresses its worst go first.
TEST(MeshConnectivityTest, PastTheCapARegistrationsWorstGoFirst) {
  MeshConnectivity connectivity;
  const std::string best = Ma("203.0.113.7", 4001);
  std::vector<std::string> told{best};
  for (size_t i = 1; i < MeshConnectivity::kMaxListenAddressesPerKey; ++i) {
    told.push_back(Ma("169.254.9." + std::to_string(i), 4001)); // link-local: ranked after the public one
  }
  connectivity.RegisterPeerListenMultiaddrs("account:bob", told);
  connectivity.RegisterPeerListenMultiaddrs("account:bob", {Ma("198.51.100.9", 4001)});
  const std::vector<std::string> book = connectivity.PeerListenBook()->at("account:bob");
  ASSERT_EQ(book.size(), MeshConnectivity::kMaxListenAddressesPerKey);
  EXPECT_NE(std::find(book.begin(), book.end(), best), book.end()) << "the first registration's best went first";
}

/**
 * Counts the "MeshConnectivity" log lines that name skipped undialable addresses, while `active`. The logger has no
 * way to remove a handler, so this one stays for the process once added, and outside its test it does nothing.
 */
struct SkippedLines : logging::Handler {
  std::atomic<bool> active{false};
  std::atomic<int> lines{0};
  std::string last;
  std::mutex mu;
  void emit(logging::Level /*level*/, const std::string& /*logger*/, const std::string& message) override {
    if (active.load() && message.find("skipped undialable") != std::string::npos) {
      std::lock_guard lock(mu);
      last = message;
      ++lines;
    }
  }
};

// However many undialable addresses a registration names, they take one log line, with their count.
TEST(MeshConnectivityTest, ARegistrationLogsItsUndialableAddressesInOneLine) {
  static const auto counter = [] {
    auto handler = std::make_shared<SkippedLines>();
    logging::getLogger("MeshConnectivity").addHandler(handler);
    return handler;
  }();
  // The line is logged at info. The process gets the logger's level back, and the handler quiet, as it found them.
  struct Restore {
    logging::Logger logger = logging::getLogger("MeshConnectivity");
    logging::Level level = logger.getLevel();
    ~Restore() {
      counter->active = false;
      logger.setLevel(level);
    }
  } restore;
  restore.logger.setLevel(logging::Level::INFO);
  counter->lines = 0;
  counter->active = true;
  MeshConnectivity connectivity;
  std::vector<std::string> told;
  for (int i = 0; i < 1000; ++i) {
    told.push_back(Ma("169.254." + std::to_string(1 + i / 250) + "." + std::to_string(1 + i % 250), 4001));
  }
  connectivity.RegisterPeerListenMultiaddrs("account:bob", told);
  EXPECT_EQ(counter->lines.load(), 1);
  std::lock_guard lock(counter->mu);
  EXPECT_NE(counter->last.find("count=1000"), std::string::npos) << counter->last;
}

// A full book takes a new key in place of the key registered longest ago.
TEST(MeshConnectivityTest, AFullListenBookLosesTheKeyRegisteredLongestAgo) {
  MeshConnectivity connectivity;
  constexpr size_t kKeys = MeshConnectivity::kMaxListenBookKeys;
  const auto key = [](size_t i) { return "account:" + std::to_string(i); };
  for (size_t i = 0; i < kKeys; ++i) {
    connectivity.RegisterPeerListenMultiaddrs(key(i), {Ma("203.0.113.7", 4001)});
  }
  connectivity.RegisterPeerListenMultiaddrs(key(0), {Ma("203.0.113.8", 4001)}); // key 1 is now the oldest
  connectivity.RegisterPeerListenMultiaddrs(key(kKeys), {Ma("203.0.113.7", 4001)});
  const auto book = connectivity.PeerListenBook();
  EXPECT_EQ(book->size(), kKeys);
  EXPECT_TRUE(book->contains(key(kKeys)));
  EXPECT_TRUE(book->contains(key(0))) << "registered again: not the oldest";
  EXPECT_FALSE(book->contains(key(1))) << "the oldest stayed";
  for (size_t i = 2; i < kKeys; ++i) {
    ASSERT_TRUE(book->contains(key(i))) << "key " << i << " left in place of the oldest";
  }
  // More keys past the full book: each takes the place of the next oldest, and the book stays at its bound.
  for (size_t i = 1; i <= 3; ++i) {
    connectivity.RegisterPeerListenMultiaddrs(key(kKeys + i), {Ma("203.0.113.7", 4001)});
    const auto after = connectivity.PeerListenBook();
    EXPECT_EQ(after->size(), kKeys) << "after key " << kKeys + i;
    EXPECT_TRUE(after->contains(key(kKeys + i)));
    EXPECT_FALSE(after->contains(key(1 + i))) << "the next oldest left";
    EXPECT_TRUE(after->contains(key(2 + i))) << "and only it";
  }
}

// A registration that tells nothing new publishes no new book; one that does, does.
TEST(MeshConnectivityTest, ARegistrationThatChangesNothingPublishesNoNewBook) {
  MeshConnectivity connectivity;
  const std::string first = Ma("203.0.113.7", 4001);
  connectivity.RegisterPeerListenMultiaddrs("account:bob", {first});
  const auto before = connectivity.PeerListenBook();
  std::string peer_id;
  connectivity.RegisterPeerListenMultiaddrs("account:bob", {first},
                                            [&peer_id](const std::string& id) { peer_id = id; });
  EXPECT_EQ(peer_id, kPeer) << "still answered";
  EXPECT_EQ(connectivity.PeerListenBook(), before) << "the same book";
  connectivity.RegisterPeerListenMultiaddrs("account:bob", {Ma("203.0.113.7", 4002)});
  EXPECT_NE(connectivity.PeerListenBook(), before);
}

// No mesh: nothing is wired, and every shared object reads as absent rather than dangling.
TEST(MeshConnectivityTest, WireWithoutAMeshLeavesNoSharedObjects) {
  MeshConnectivity connectivity;
  MeshMediaRelay media_relay(connectivity);
  connectivity.Wire();
  media_relay.Wire();
  const MediaRelayReachPorts ports = media_relay.RelayReachPorts();
  EXPECT_EQ(ports.relay, nullptr);
  EXPECT_EQ(ports.service_reach, nullptr);
  EXPECT_FALSE(media_relay.AmpRelayAvailable());
  EXPECT_FALSE(connectivity.TryEnsurePeerReachable("peer"));
}

// docs/THREADING.md, rule 1: the candidate policy is the app's, pushed from any thread; the
// mesh publishes it as is (the Amp IO side reads the snapshot) and keeps it across Wire.
TEST(MeshConnectivityTest, HopPolicyIsTheAppsPushedSnapshot) {
  {
    MeshConnectivity connectivity;
    EXPECT_TRUE(connectivity.HopPolicy()->Seeds().empty());
    MeshHopCandidate seed;
    seed.peer_id = "12D3KooWSeedA";
    MeshHopPolicy policy;
    seed.roles = kReachRoleSeed;
    policy.candidates = {seed};
    std::thread([&connectivity, policy]() { connectivity.SetHopPolicy(policy); }).join();
    ASSERT_EQ(connectivity.HopPolicy()->Seeds().size(), 1u);
    EXPECT_EQ(connectivity.HopPolicy()->Seeds().front().peer_id, "12D3KooWSeedA");

    connectivity.Wire(); // no mesh: nothing wired; the pushed policy stays
    ASSERT_EQ(connectivity.HopPolicy()->Seeds().size(), 1u);
    connectivity.Clear();
    EXPECT_TRUE(connectivity.HopPolicy()->Seeds().empty()) << "teardown drops it";
  }
}

// One list, each candidate with its roles (docs/PEER_REACH.md § 3.3): every role reads its view
// in the policy's order; introducers ask contacts first.
TEST(MeshConnectivityTest, EachRoleReadsItsViewOfTheOneList) {
  const auto hop = [](const char* id, MeshHopAffinity affinity, uint32_t roles) {
    MeshHopCandidate c;
    c.peer_id = id;
    c.affinity = affinity;
    c.roles = roles;
    return c;
  };
  MeshHopPolicy policy;
  policy.candidates = {
      hop("QmSeedA", MeshHopAffinity::OrgSeed, kReachRoleRendezvous | kReachRoleSeed | kReachRoleIntroducer),
      hop("QmFriend", MeshHopAffinity::Contact, kReachRoleRendezvous | kReachRoleIntroducer),
      hop("QmVolunteer", MeshHopAffinity::DirectoryNode, kReachRoleRendezvous | kReachRoleSeed),
      hop("QmStranger", MeshHopAffinity::DhtDiscovered, kReachRoleRendezvous),
      hop("QmMediaOnly", MeshHopAffinity::DirectoryNode, 0),
  };
  const auto ids = [](const std::vector<MeshHopCandidate>& hops) {
    std::vector<std::string> out;
    for (const auto& h : hops) {
      out.push_back(h.peer_id);
    }
    return out;
  };
  EXPECT_EQ(ids(policy.Rendezvous()), (std::vector<std::string>{"QmSeedA", "QmFriend", "QmVolunteer", "QmStranger"}));
  EXPECT_EQ(ids(policy.Seeds()), (std::vector<std::string>{"QmSeedA", "QmVolunteer"}));
  const MeshPunchIntroducers introducers = policy.Introducers();
  EXPECT_EQ(introducers.contact_peer_ids, std::vector<std::string>{"QmFriend"});
  EXPECT_EQ(introducers.seed_peer_ids, std::vector<std::string>{"QmSeedA"});
}

} // namespace
} // namespace pp::mesh
