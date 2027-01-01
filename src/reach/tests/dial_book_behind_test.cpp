// IDialRegistry::BookBehind on the registry the mesh wires (PeerSessionDialRegistry), over a chat port that keeps a
// dial book of its own: what it refuses, what it counts, when a booking ends and what its end takes back
// (docs/PEER_REACH.md § 4.2c). The Amp clock is in the test's hand: a booking's time runs out when the test says.
#include "mesh/reach/PeerSessionDialRegistry.h"

#include "mesh/host/ChatPeerLinks.h"
#include "amp/link/AdpMultiaddr.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace pp::mesh {
namespace {

using namespace std::chrono_literals;

constexpr const char* kPeer = "12D3KooWBookedPeer";
constexpr const char* kOther = "12D3KooWAnotherPeer";

std::string At(const std::string& ip, const int port = 4001, const std::string& peer = kPeer) {
  const bool v6 = ip.find(':') != std::string::npos;
  return std::string(v6 ? "/ip6/" : "/ip4/") + ip + "/udp/" + std::to_string(port) + "/adp/2/p2p/" + peer;
}

/** A dial book of its own (Amp's marks: an appended address is taken back while marked) and one link per peer. */
class BookLinks final : public IChatPeerLinks {
public:
  std::map<std::string, std::vector<std::string>> book;
  std::set<std::pair<std::string, std::string>> marked;
  std::map<std::string, pp::amp::LinkSnapshotEx> links;
  int appends = 0;
  int removes = 0;

  /** The peer's direct link at `multiaddr` (its IP and port), in `phase`. */
  void LinkAt(const std::string& peer, const std::string& multiaddr,
              const pp::amp::PeerLinkPhase phase = pp::amp::PeerLinkPhase::Connected) {
    pp::amp::LinkSnapshotEx link;
    link.peer_id = peer;
    link.base.phase = phase;
    link.path_kind = pp::amp::LinkPathKind::Direct;
    link.remote = pp::amp::ParseAdpMultiaddr(multiaddr)->endpoint;
    links[peer] = link;
  }

  bool Holds(const std::string& peer, const std::string& multiaddr) const {
    const auto it = book.find(peer);
    return it != book.end() && std::find(it->second.begin(), it->second.end(), multiaddr) != it->second.end();
  }

  Roe<bool> AppendEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    ++appends;
    if (Holds(peer_key, multiaddr)) {
      return false;
    }
    book[peer_key].push_back(multiaddr);
    marked.insert({peer_key, multiaddr});
    return true;
  }
  bool RemoveEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    ++removes;
    if (marked.erase({peer_key, multiaddr}) == 0) {
      return false;
    }
    auto& held = book[peer_key];
    held.erase(std::remove(held.begin(), held.end(), multiaddr), held.end());
    if (held.empty()) {
      book.erase(peer_key);
    }
    return true;
  }
  /** What a registration does to a mark (Amp v10.2): the address is the registrant's now. */
  Roe<void> RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    marked.erase({peer_key, multiaddr});
    if (!Holds(peer_key, multiaddr)) {
      book[peer_key].insert(book[peer_key].begin(), multiaddr);
    }
    return {};
  }

  std::optional<std::string> PreferredMultiaddr(const std::string& peer_id) const override {
    const auto it = book.find(peer_id);
    return it == book.end() ? std::nullopt : std::optional<std::string>(it->second.front());
  }
  pp::amp::LinkSnapshotEx SnapshotByPeerId(const std::string& peer_id) const override {
    const auto it = links.find(peer_id);
    return it == links.end() ? pp::amp::LinkSnapshotEx{} : it->second;
  }
  void EnsureAssociation(const std::string&, LinkCb on_complete) override {
    on_complete(DialFailure::Of(DialErr::Generic, "no dial here"));
  }
  void OpenChannel(const std::string&, const std::string&, pp::amp::ChannelPolicy, ChannelCb on_complete) override {
    on_complete(ChannelRoe(Failure::Of(Err::Generic, "no channel here")));
  }
  void EstablishNestedOverCarrier(const std::string&, std::shared_ptr<pp::amp::ChannelSession>, bool,
                                  LinkCb on_complete) override {
    on_complete(DialFailure::Of(DialErr::Generic, "no carrier here"));
  }
  void SetProtocolHandler(const std::string&, ProtocolHandler) override {}
  void RemoveProtocolHandler(const std::string&) override {}
  MeshPeerLinkSnapshot GetLinkSnapshot(const std::string&) const override { return {}; }
  bool IsConnected(const std::string&) const override { return false; }
  bool IsReachable(const std::string&) const override { return false; }
  void MarkWarm(const std::string&) override {}
  void WhenChannelOpen(const std::string&, uint32_t, int64_t, std::function<void(bool ok)> done) override {
    done(false);
  }
  std::shared_ptr<pp::amp::ChannelSession> BindChannel(const std::string&, uint32_t, pp::amp::ChannelPolicy,
                                                       pp::amp::ChannelSession::FrameHandler,
                                                       pp::amp::ChannelSession::ClosedCallback) override {
    return nullptr;
  }
  std::shared_ptr<pp::amp::ChannelSession> BindChannelOnLink(pp::amp::LinkHandle, uint32_t, pp::amp::ChannelPolicy,
                                                             pp::amp::ChannelSession::FrameHandler,
                                                             pp::amp::ChannelSession::ClosedCallback) override {
    return nullptr;
  }
};

/** The registry over BookLinks; the io lane runs a task at once, and the Amp clock's timers wait for Fire. */
struct Bench {
  BookLinks links;
  std::vector<std::pair<std::chrono::milliseconds, std::function<void()>>> timers;
  std::unique_ptr<PeerSessionDialRegistry> registry = std::make_unique<PeerSessionDialRegistry>();

  Bench() {
    registry->SetAmpLinks(&links);
    registry->SetPostAfter([this](const std::chrono::milliseconds after, std::function<void()> task) {
      timers.emplace_back(after, std::move(task));
    });
  }

  Roe<DialBooking> Book(const std::string& multiaddr, const std::chrono::milliseconds most = 30s,
                        const std::string& peer = kPeer) {
    return registry->BookBehind(peer, multiaddr, most);
  }

  /** Every timer armed so far runs out. */
  void Fire() {
    auto due = std::move(timers);
    timers.clear();
    for (auto& [after, task] : due) {
      task();
    }
  }
};

// ---- ends: what is taken back, what stays ----

TEST(DialBookBehindTest, AtItsEndABookingTakesBackTheAddressItAdded) {
  Bench bench;
  auto booking = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(booking) << booking.error().message;
  EXPECT_TRUE(bench.links.Holds(kPeer, At("203.0.113.5")));
  booking->End();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.5")));
  EXPECT_EQ(bench.links.removes, 1);
}

// Two bookings of one address: the one that added it holds it; the other's end takes nothing back.
TEST(DialBookBehindTest, ABookingThatFoundTheAddressHeldTakesNothingBack) {
  Bench bench;
  auto first = bench.Book(At("203.0.113.5"));
  auto second = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(first && second);
  second->End();
  EXPECT_TRUE(bench.links.Holds(kPeer, At("203.0.113.5"))) << "the first booking's address";
  EXPECT_EQ(bench.links.removes, 0);
  first->End();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.5")));
}

TEST(DialBookBehindTest, AnAddressThePeersDirectLinkStandsAtStays) {
  Bench bench;
  auto booking = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(booking);
  bench.links.LinkAt(kPeer, At("203.0.113.5"));
  booking->End();
  EXPECT_TRUE(bench.links.Holds(kPeer, At("203.0.113.5")));
  EXPECT_EQ(bench.links.removes, 0);
}

// The link's remote address as a dual-stack socket reports it: an IPv4-mapped IPv6 address is its IPv4 one.
TEST(DialBookBehindTest, ALinkAtTheIpv4MappedFormStandsAtTheIpv4Address) {
  Bench bench;
  auto booking = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(booking);
  bench.links.LinkAt(kPeer, At("::ffff:203.0.113.5"));
  booking->End();
  EXPECT_TRUE(bench.links.Holds(kPeer, At("203.0.113.5")));
}

TEST(DialBookBehindTest, ALinkAtAnotherPortOrNotYetConnectedKeepsNothing) {
  Bench bench;
  auto other_port = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(other_port);
  bench.links.LinkAt(kPeer, At("203.0.113.5", 4002));
  other_port->End();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.5")));

  auto dialling = bench.Book(At("203.0.113.6"));
  ASSERT_TRUE(dialling);
  bench.links.LinkAt(kPeer, At("203.0.113.6"), pp::amp::PeerLinkPhase::Dialing);
  dialling->End();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.6")));

  auto another_peers = bench.Book(At("203.0.113.7"));
  ASSERT_TRUE(another_peers);
  bench.links.LinkAt(kPeer, At("203.0.113.7"));
  bench.links.links[kPeer].peer_id = kOther; // the snapshot found names another peer
  another_peers->End();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.7")));
}

// Registered since: the address is the registrant's, and the booking's end leaves it.
TEST(DialBookBehindTest, AnAddressRegisteredMeanwhileStays) {
  Bench bench;
  auto booking = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(booking);
  ASSERT_TRUE(bench.links.RegisterEndpoint(kPeer, At("203.0.113.5")));
  booking->End();
  EXPECT_TRUE(bench.links.Holds(kPeer, At("203.0.113.5")));
}

// ---- when it ends ----

TEST(DialBookBehindTest, ABookingEndsWhenItsTimeRunsOutAndOnlyOnce) {
  Bench bench;
  auto booking = bench.Book(At("203.0.113.5"), 10s);
  ASSERT_TRUE(booking);
  ASSERT_EQ(bench.timers.size(), 1U);
  EXPECT_EQ(bench.timers.front().first, 10s);
  bench.Fire();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.5")));
  booking->End();
  booking->End();
  EXPECT_EQ(bench.links.removes, 1);
}

TEST(DialBookBehindTest, ABookingEndsWhenItsHandleGoesNotWhenItMoves) {
  Bench bench;
  {
    auto booking = bench.Book(At("203.0.113.5"));
    ASSERT_TRUE(booking);
    DialBooking moved = std::move(*booking);
    booking->End(); // the moved-from handle holds nothing
    EXPECT_TRUE(bench.links.Holds(kPeer, At("203.0.113.5")));
  }
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.5")));
  EXPECT_EQ(bench.links.removes, 1);
  bench.Fire(); // its time runs out after: nothing more
  EXPECT_EQ(bench.links.removes, 1);
}

// ---- `most` ----

TEST(DialBookBehindTest, ALongerTimeIsHeldToSixtySeconds) {
  Bench bench;
  ASSERT_TRUE(bench.Book(At("203.0.113.5"), 5min));
  ASSERT_TRUE(bench.Book(At("203.0.113.6"), IDialRegistry::kBookBehindMost));
  ASSERT_TRUE(bench.Book(At("203.0.113.7"), 1ms));
  ASSERT_EQ(bench.timers.size(), 3U);
  EXPECT_EQ(bench.timers[0].first, IDialRegistry::kBookBehindMost);
  EXPECT_EQ(bench.timers[1].first, IDialRegistry::kBookBehindMost);
  EXPECT_EQ(bench.timers[2].first, 1ms);
  EXPECT_EQ(IDialRegistry::kBookBehindMost, 60s);
}

TEST(DialBookBehindTest, ATimeOfZeroOrLessIsRefused) {
  Bench bench;
  EXPECT_FALSE(bench.Book(At("203.0.113.5"), 0ms));
  EXPECT_FALSE(bench.Book(At("203.0.113.5"), -1ms));
  EXPECT_FALSE(bench.Book(At("203.0.113.5"), std::chrono::milliseconds::min()));
  EXPECT_EQ(bench.links.appends, 0);
  EXPECT_TRUE(bench.timers.empty());
}

// ---- what is refused ----

TEST(DialBookBehindTest, AnEmptyPeerOrAnAddressNotNamingItIsRefused) {
  Bench bench;
  EXPECT_FALSE(bench.Book(At("203.0.113.5"), 30s, ""));
  EXPECT_FALSE(bench.Book(""));
  EXPECT_FALSE(bench.Book("not an address"));
  EXPECT_FALSE(bench.Book(At("203.0.113.5", 4001, kOther))) << "names another peer";
  EXPECT_FALSE(bench.Book("/dns4/relay.example.org/udp/4001/adp/2/p2p/" + std::string(kPeer))) << "a hostname";
  EXPECT_FALSE(bench.Book("/ip4/203.0.113.5/udp/4001/adp/1.0.0/p2p/" + std::string(kPeer))) << "another wire";
  EXPECT_EQ(bench.links.appends, 0);
}

// The punch paths' rule (IsUsableAdpListen): what no peer is reached at from here.
TEST(DialBookBehindTest, AnAddressNotUsableFromHereIsRefused) {
  Bench bench;
  for (const std::string ip : {"0.0.0.0", "::", "127.0.0.1", "::1", "169.254.75.55", "fe80::1", "192.168.122.5"}) {
    EXPECT_FALSE(bench.Book(At(ip))) << ip;
  }
  // An IPv4-mapped address is read as its IPv4 one.
  for (const std::string ip : {"::ffff:127.0.0.1", "::ffff:169.254.75.55", "::ffff:0.0.0.0"}) {
    EXPECT_FALSE(bench.Book(At(ip))) << ip;
  }
  EXPECT_EQ(bench.links.appends, 0);
  for (const std::string ip : {"203.0.113.5", "192.168.1.20", "10.0.0.7", "2001:db8::20", "::ffff:203.0.113.6"}) {
    EXPECT_TRUE(bench.Book(At(ip))) << ip;
  }
}

TEST(DialBookBehindTest, ARegistryWithNoLinksOrNoClockRefuses) {
  PeerSessionDialRegistry no_links;
  no_links.SetPostAfter([](std::chrono::milliseconds, std::function<void()>) {});
  EXPECT_FALSE(no_links.BookBehind(kPeer, At("203.0.113.5"), 30s));
  BookLinks links;
  PeerSessionDialRegistry no_clock;
  no_clock.SetAmpLinks(&links);
  EXPECT_FALSE(no_clock.BookBehind(kPeer, At("203.0.113.5"), 30s));
  EXPECT_EQ(links.appends, 0);
}

// ---- how many ----

TEST(DialBookBehindTest, AtMostFourOpenForOnePeerAndAnEndedOneMakesRoom) {
  Bench bench;
  std::vector<DialBooking> open;
  for (int i = 0; i < 4; ++i) {
    auto booking = bench.Book(At("203.0.113." + std::to_string(10 + i)));
    ASSERT_TRUE(booking) << i;
    open.push_back(std::move(*booking));
  }
  EXPECT_FALSE(bench.Book(At("203.0.113.20")));
  EXPECT_TRUE(bench.Book(At("203.0.113.20", 4001, kOther), 30s, kOther)) << "another peer has its own four";
  open.front().End();
  EXPECT_TRUE(bench.Book(At("203.0.113.20")));
  EXPECT_EQ(IDialRegistry::kBookBehindPerPeer, 4U);
}

TEST(DialBookBehindTest, AtMostSixtyFourOpenOnARegistryAndATimeRunOutMakesRoom) {
  Bench bench;
  std::vector<DialBooking> open;
  for (int i = 0; i < 64; ++i) {
    const std::string peer = "12D3KooWPeer" + std::to_string(i);
    auto booking = bench.Book(At("203.0.113.5", 4001, peer), 30s, peer);
    ASSERT_TRUE(booking) << i;
    open.push_back(std::move(*booking));
  }
  EXPECT_FALSE(bench.Book(At("203.0.113.5")));
  bench.Fire();
  EXPECT_TRUE(bench.Book(At("203.0.113.5")));
  EXPECT_EQ(IDialRegistry::kBookBehindOpen, 64U);
}

// ---- the registry goes first ----

TEST(DialBookBehindTest, ABookingOpenWhenTheRegistryGoesIsLeftAndEndsSafely) {
  Bench bench;
  auto booking = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(booking);
  bench.registry.reset();
  booking->End();
  bench.Fire();
  EXPECT_TRUE(bench.links.Holds(kPeer, At("203.0.113.5")));
  EXPECT_EQ(bench.links.removes, 0);
}

} // namespace
} // namespace pp::mesh
