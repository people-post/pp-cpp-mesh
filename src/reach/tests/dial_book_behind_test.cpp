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
  int keeps = 0;
  /** Amp's book refuses every append (the key's candidates full, a new key in a full book). */
  bool refuse = false;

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
    if (refuse) {
      return Error("dial book: refused");
    }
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
  /** Amp's KeepEndpoint (v10.3): the mark goes; the address stays where it is. */
  bool KeepEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    ++keeps;
    return marked.erase({peer_key, multiaddr}) > 0;
  }
  /** Amp's HeldMultiaddr: the first address the peer's list holds that is not marked. */
  std::optional<std::string> HeldMultiaddr(const std::string& peer_id) const override {
    const auto it = book.find(peer_id);
    if (it == book.end()) {
      return std::nullopt;
    }
    for (const std::string& held : it->second) {
      if (marked.count({peer_id, held}) == 0) {
        return held;
      }
    }
    return std::nullopt;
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
  MeshPeerLinkSnapshot GetLinkSnapshot(const std::string& peer_key) const override {
    MeshPeerLinkSnapshot snap;
    snap.has_endpoint = book.count(peer_key) > 0;
    snap.has_own_endpoint = HeldMultiaddr(peer_key).has_value();
    return snap;
  }
  std::set<std::string> connected;
  bool IsConnected(const std::string& peer_key) const override { return connected.count(peer_key) > 0; }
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

// Two bookings of one address, the one that added it ending first: the other, open, holds it until its own end.
TEST(DialBookBehindTest, ABookingEndedWhileAnotherOfItsAddressIsOpenLeavesItToThatOne) {
  Bench bench;
  auto first = bench.Book(At("203.0.113.5"));
  auto second = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(first && second);
  first->End();
  EXPECT_TRUE(bench.links.Holds(kPeer, At("203.0.113.5"))) << "the second booking's now";
  EXPECT_EQ(bench.links.removes, 0);
  second->End();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.5"))) << "taken back at the second's end";
  EXPECT_EQ(bench.links.removes, 1);
}

// Two peers booked at one IP and port, each address naming its own peer: each address goes at its own booking's end,
// never passed on to the other peer's booking.
TEST(DialBookBehindTest, TwoPeersBookedAtOneIpAndPortEachTakeTheirOwnBack) {
  Bench bench;
  auto mine = bench.Book(At("203.0.113.5"));
  auto theirs = bench.Book(At("203.0.113.5", 4001, kOther), 30s, kOther);
  ASSERT_TRUE(mine && theirs);
  mine->End();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.5"))) << "taken back at its own end";
  EXPECT_TRUE(bench.links.Holds(kOther, At("203.0.113.5", 4001, kOther)));
  theirs->End();
  EXPECT_FALSE(bench.links.Holds(kOther, At("203.0.113.5", 4001, kOther)));
  EXPECT_EQ(bench.links.removes, 2);
}

// A booking on new links (SetAmpLinks with no EndBookings) and one of the same address open on the old: the new one's
// end takes its address back from the new links, never passing it to the booking on the old ones.
TEST(DialBookBehindTest, ABookingOnNewLinksTakesItsAddressBackThoughOneOnTheOldIsOpen) {
  Bench bench;
  auto old_one = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(old_one);
  BookLinks other;
  bench.registry->SetAmpLinks(&other);
  auto new_one = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(new_one);
  ASSERT_TRUE(other.Holds(kPeer, At("203.0.113.5")));
  new_one->End();
  EXPECT_FALSE(other.Holds(kPeer, At("203.0.113.5"))) << "taken back from the new links at its own end";
  EXPECT_EQ(other.removes, 1);
  old_one->End();
  EXPECT_EQ(bench.links.removes, 0) << "the old links are no longer the registry's";
}

/** A registry whose io lane is in the test's hand: each task waits in `lane` until the test runs it. */
struct LaneBench : Bench {
  std::vector<std::function<void()>> lane;
  LaneBench() {
    registry->SetPostIo([this](std::function<void()> task) { lane.push_back(std::move(task)); });
  }
  /** The tasks waiting, in the order `order` gives (their places in `lane`); the lane is empty after. */
  void Run(const std::vector<size_t>& order) {
    auto tasks = std::move(lane);
    lane.clear();
    for (const size_t i : order) {
      tasks.at(i)();
    }
  }
  void RunAll() {
    while (!lane.empty()) {
      auto tasks = std::move(lane);
      lane.clear();
      for (auto& task : tasks) {
        task();
      }
    }
  }
};

// The lane's order decides. A booking whose append runs after another's end took the address back appends it again
// itself, and takes it back at its own end.
TEST(DialBookBehindTest, ABookingWhoseAppendRunsAfterAnEndAppendsTheAddressAgain) {
  LaneBench bench;
  auto first = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(first);
  bench.RunAll();
  ASSERT_TRUE(bench.links.Holds(kPeer, At("203.0.113.5")));
  first->End(); // its taking back waits for the lane
  auto second = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(second);
  bench.Run({0, 1}); // the first's taking back, then the second's append
  EXPECT_EQ(bench.links.removes, 1) << "the first's end took its address back";
  EXPECT_EQ(bench.links.appends, 2) << "the second added it again";
  EXPECT_TRUE(bench.links.Holds(kPeer, At("203.0.113.5")));
  second->End();
  bench.RunAll();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.5")));
}

// A booking whose append runs before another's end takes the address back (the end called first, its taking back
// posted last) takes the address over: it is held until that booking's own end.
TEST(DialBookBehindTest, ABookingWhoseAppendRanBeforeAnEndTakesTheAddressOver) {
  LaneBench bench;
  auto first = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(first);
  bench.RunAll();
  first->End();
  auto second = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(second);
  bench.Run({1, 0}); // the second's append (the address is there: it adds nothing), then the first's taking back
  EXPECT_TRUE(bench.links.Holds(kPeer, At("203.0.113.5"))) << "the second booking's now";
  EXPECT_EQ(bench.links.removes, 0);
  second->End();
  bench.RunAll();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.5"))) << "taken back at the second's end";
}

// The same across a reset: a booking made after EndBookings, its append run before the bookings' taking back, takes
// the address over.
TEST(DialBookBehindTest, ABookingMadeAfterEndingTheBookingsTakesTheirAddressOver) {
  LaneBench bench;
  auto first = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(first);
  bench.RunAll();
  bench.registry->EndBookings();
  auto second = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(second);
  bench.Run({1, 0});
  EXPECT_TRUE(bench.links.Holds(kPeer, At("203.0.113.5"))) << "the second booking's now";
  second->End();
  bench.RunAll();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.5")));
}

// At the last booking's end, an address the peer's direct link stands at is kept as the peer's own: HeldMultiaddr
// answers it from then on, and no later end takes it back.
TEST(DialBookBehindTest, AnAddressTheLinkStandsAtIsKeptAsThePeersOwn) {
  Bench bench;
  auto booking = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(booking);
  EXPECT_EQ(bench.registry->HeldMultiaddr(kPeer), std::nullopt) << "booked alone";
  bench.links.LinkAt(kPeer, At("203.0.113.5"));
  booking->End();
  EXPECT_EQ(bench.links.keeps, 1);
  EXPECT_EQ(bench.registry->HeldMultiaddr(kPeer), std::optional<std::string>(At("203.0.113.5"))) << "kept";
  EXPECT_FALSE(bench.links.RemoveEndpoint(kPeer, At("203.0.113.5"))) << "nothing left to take back";
}

// The registry's reads of an address of the key's own pass over a booked one: HeldMultiaddr answers none and
// IsDialableByOwnAddress no for a peer booked alone, where PreferredMultiaddr and IsDialable answer the booking.
TEST(DialBookBehindTest, TheRegistrysReadsOfTheKeysOwnAddressPassOverABookedOne) {
  Bench bench;
  auto booking = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(booking);
  EXPECT_EQ(bench.registry->PreferredMultiaddr(kPeer), std::optional<std::string>(At("203.0.113.5")));
  EXPECT_TRUE(bench.registry->IsDialable(kPeer));
  EXPECT_EQ(bench.registry->HeldMultiaddr(kPeer), std::nullopt);
  EXPECT_FALSE(bench.registry->IsDialableByOwnAddress(kPeer));
  bench.links.connected.insert(kPeer);
  EXPECT_TRUE(bench.registry->IsDialableByOwnAddress(kPeer)) << "connected: yes";
  EXPECT_EQ(bench.registry->HeldMultiaddr(kPeer), std::nullopt);
  bench.links.connected.erase(kPeer);
  ASSERT_TRUE(bench.links.RegisterEndpoint(kPeer, At("203.0.113.9")));
  EXPECT_EQ(bench.registry->HeldMultiaddr(kPeer), std::optional<std::string>(At("203.0.113.9")));
  EXPECT_TRUE(bench.registry->IsDialableByOwnAddress(kPeer));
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

// Only ::ffff:a.b.c.d is an IPv4 address carried in IPv6: a global IPv6 address with ffff at bytes 10-11 and the booked
// IPv4 address in its last four bytes stands at none.
TEST(DialBookBehindTest, ALinkAtAGlobalIpv6AddressEndingInTheIpv4OneStandsAtNone) {
  Bench bench;
  auto booking = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(booking);
  bench.links.LinkAt(kPeer, At("2001:db8::ffff:cb00:7105")); // cb00:7105 is 203.0.113.5
  booking->End();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.5")));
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

// An IPv6 link stands at its own address only (all sixteen bytes, and the family); a carrier link stands at none.
TEST(DialBookBehindTest, AnIpv6LinkStandsAtItsOwnAddressOnlyAndACarrierLinkAtNone) {
  Bench bench;
  auto same_prefix = bench.Book(At("2001:db8::5"));
  ASSERT_TRUE(same_prefix);
  bench.links.LinkAt(kPeer, At("2001:db8::6")); // the same /32
  same_prefix->End();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("2001:db8::5")));

  auto other_family = bench.Book(At("2001:db8::7"));
  ASSERT_TRUE(other_family);
  bench.links.LinkAt(kPeer, At("32.1.13.184")); // its four bytes are 2001:0db8's
  other_family->End();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("2001:db8::7")));

  auto own = bench.Book(At("2001:db8::8"));
  ASSERT_TRUE(own);
  bench.links.LinkAt(kPeer, At("2001:db8::8"));
  own->End();
  EXPECT_TRUE(bench.links.Holds(kPeer, At("2001:db8::8")));

  auto carried = bench.Book(At("203.0.113.9"));
  ASSERT_TRUE(carried);
  bench.links.LinkAt(kPeer, At("203.0.113.9"));
  bench.links.links[kPeer].path_kind = pp::amp::LinkPathKind::Carrier;
  carried->End();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.9")));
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

// A booking move-assigned over a handle holding an open one ends the open one.
TEST(DialBookBehindTest, ABookingMovedOverAnOpenOneEndsTheOpenOne) {
  Bench bench;
  auto held = bench.Book(At("203.0.113.5"));
  auto next = bench.Book(At("203.0.113.6"));
  ASSERT_TRUE(held && next);
  *held = std::move(*next);
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.5")));
  EXPECT_TRUE(bench.links.Holds(kPeer, At("203.0.113.6")));
  held->End();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.6")));
  EXPECT_EQ(bench.links.removes, 2);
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

// The usable rule judges the address as parsed: every spelling, and each whole range.
TEST(DialBookBehindTest, AnAddressNotUsableFromHereIsRefusedInAnySpelling) {
  Bench bench;
  for (const std::string ip :
       {"127.0.0.01", "127.0.0.2", "0.0.0.00", "0:0:0:0:0:0:0:1", "::0001", "fE80::1", "fe90::1", "::ffff:127.0.0.2"}) {
    EXPECT_FALSE(bench.Book(At(ip))) << ip;
  }
  EXPECT_EQ(bench.links.appends, 0);
  for (const std::string ip : {"128.0.0.1", "fec0::1", "10.0.122.1"}) {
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

// ---- Amp's book refuses ----

// The booking is returned before the lane reaches Amp's book: refused there, it holds nothing, and it counts until its
// end.
TEST(DialBookBehindTest, ABookingAmpsBookRefusedHoldsNothingAndCountsUntilItsEnd) {
  Bench bench;
  bench.links.refuse = true;
  std::vector<DialBooking> open;
  for (int i = 0; i < 4; ++i) {
    auto booking = bench.Book(At("203.0.113." + std::to_string(10 + i)));
    ASSERT_TRUE(booking) << i;
    open.push_back(std::move(*booking));
  }
  EXPECT_EQ(bench.links.appends, 4);
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.10")));
  EXPECT_FALSE(bench.Book(At("203.0.113.20"))) << "each counts until its end";
  for (auto& booking : open) {
    booking.End();
  }
  EXPECT_EQ(bench.links.removes, 0) << "nothing is taken back";
  bench.links.refuse = false;
  EXPECT_TRUE(bench.Book(At("203.0.113.20")));

  // Its time running out ends a refused booking too.
  bench.links.refuse = true;
  std::vector<DialBooking> timed;
  for (int i = 0; i < 4; ++i) {
    auto booking = bench.Book(At("203.0.113." + std::to_string(30 + i), 4001, kOther), 30s, kOther);
    ASSERT_TRUE(booking) << i;
    timed.push_back(std::move(*booking));
  }
  EXPECT_FALSE(bench.Book(At("203.0.113.40", 4001, kOther), 30s, kOther));
  const int removes = bench.links.removes;
  bench.Fire();
  EXPECT_EQ(bench.links.removes, removes) << "nothing is taken back";
  bench.links.refuse = false;
  EXPECT_TRUE(bench.Book(At("203.0.113.40", 4001, kOther), 30s, kOther)) << "the places came back";
}

// ---- an end with no links, or other links ----

// An end stops the counting whatever the links: with none set, nothing is taken back, and the places come back.
TEST(DialBookBehindTest, BookingsEndedWithNoLinksGiveTheirPlacesBack) {
  Bench bench;
  std::vector<DialBooking> of_peer;
  for (int i = 0; i < 4; ++i) {
    auto booking = bench.Book(At("203.0.113." + std::to_string(10 + i)));
    ASSERT_TRUE(booking) << i;
    of_peer.push_back(std::move(*booking));
  }
  std::vector<DialBooking> others;
  for (int i = 0; i < 60; ++i) {
    const std::string peer = "12D3KooWPeer" + std::to_string(i);
    auto booking = bench.Book(At("203.0.113.5", 4001, peer), 30s, peer);
    ASSERT_TRUE(booking) << i;
    others.push_back(std::move(*booking));
  }
  bench.registry->SetAmpLinks(nullptr);
  for (auto& booking : of_peer) {
    booking.End();
  }
  for (auto& booking : others) {
    booking.End();
  }
  EXPECT_EQ(bench.links.removes, 0);
  bench.registry->SetAmpLinks(&bench.links);
  EXPECT_TRUE(bench.Book(At("203.0.113.20"))) << "a fifth for the peer";
  std::vector<DialBooking> again;
  for (int i = 0; i < 63; ++i) {
    const std::string peer = "12D3KooWAgain" + std::to_string(i);
    auto booking = bench.Book(At("203.0.113.6", 4001, peer), 30s, peer);
    ASSERT_TRUE(booking) << i;
    again.push_back(std::move(*booking));
  }
}

// Links set to another object while a booking is open: its end gives its place back and takes nothing from either.
TEST(DialBookBehindTest, ABookingOpenAcrossOtherLinksTakesNothingFromThemAndGivesItsPlaceBack) {
  Bench bench;
  std::vector<DialBooking> open;
  for (int i = 0; i < 4; ++i) {
    auto booking = bench.Book(At("203.0.113." + std::to_string(10 + i)));
    ASSERT_TRUE(booking) << i;
    open.push_back(std::move(*booking));
  }
  BookLinks other;
  bench.registry->SetAmpLinks(&other);
  ASSERT_TRUE(other.RegisterEndpoint(kPeer, At("203.0.113.10")));
  for (auto& booking : open) {
    booking.End();
  }
  EXPECT_EQ(other.removes, 0);
  EXPECT_EQ(bench.links.removes, 0);
  EXPECT_TRUE(other.Holds(kPeer, At("203.0.113.10")));
  EXPECT_TRUE(bench.Book(At("203.0.113.20")));
  EXPECT_EQ(other.appends, 1);
}

// Links set to another object, then the time runs out: nothing is taken from either, and the places come back.
TEST(DialBookBehindTest, ATimeRunOutAcrossOtherLinksTakesNothingFromEitherAndGivesItsPlaceBack) {
  Bench bench;
  std::vector<DialBooking> open;
  for (int i = 0; i < 4; ++i) {
    auto booking = bench.Book(At("203.0.113." + std::to_string(10 + i)));
    ASSERT_TRUE(booking) << i;
    open.push_back(std::move(*booking));
  }
  BookLinks other;
  bench.registry->SetAmpLinks(&other);
  ASSERT_TRUE(other.RegisterEndpoint(kPeer, At("203.0.113.10")));
  bench.Fire();
  EXPECT_EQ(other.removes, 0);
  EXPECT_EQ(bench.links.removes, 0);
  EXPECT_TRUE(bench.links.Holds(kPeer, At("203.0.113.10")));
  EXPECT_TRUE(other.Holds(kPeer, At("203.0.113.10")));
  EXPECT_TRUE(bench.Book(At("203.0.113.20"))) << "the places came back";
}

// ---- a reset with the transport running ----

// EndBookings (the live reset, while the links are set): every open booking ends now and what each added goes.
TEST(DialBookBehindTest, EndingTheBookingsTakesBackWhatEachAddedAndEndsThemOnce) {
  Bench bench;
  auto first = bench.Book(At("203.0.113.5"));
  auto second = bench.Book(At("203.0.113.6", 4001, kOther), 30s, kOther);
  auto standing = bench.Book(At("203.0.113.7"));
  ASSERT_TRUE(first && second && standing);
  bench.links.LinkAt(kPeer, At("203.0.113.7"));
  bench.registry->EndBookings();
  bench.registry.reset();
  EXPECT_FALSE(bench.links.Holds(kPeer, At("203.0.113.5")));
  EXPECT_FALSE(bench.links.Holds(kOther, At("203.0.113.6")));
  EXPECT_TRUE(bench.links.Holds(kPeer, At("203.0.113.7"))) << "the link stands at it";
  EXPECT_EQ(bench.links.removes, 2);
  first->End();
  bench.Fire();
  EXPECT_EQ(bench.links.removes, 2) << "each ends once";
}

TEST(DialBookBehindTest, EndingTheBookingsGivesTheirPlacesBack) {
  Bench bench;
  std::vector<DialBooking> open;
  for (int i = 0; i < 4; ++i) {
    auto booking = bench.Book(At("203.0.113." + std::to_string(10 + i)));
    ASSERT_TRUE(booking) << i;
    open.push_back(std::move(*booking));
  }
  bench.registry->EndBookings();
  EXPECT_EQ(bench.links.removes, 4);
  for (auto& booking : open) {
    booking.End();
  }
  EXPECT_EQ(bench.links.removes, 4) << "each ends once";
  EXPECT_TRUE(bench.Book(At("203.0.113.20")));
}

// Bookings made on links set before: ending them takes nothing from either.
TEST(DialBookBehindTest, EndingTheBookingsTakesNothingFromLinksSetBefore) {
  Bench bench;
  auto booking = bench.Book(At("203.0.113.5"));
  ASSERT_TRUE(booking);
  BookLinks other;
  bench.registry->SetAmpLinks(&other);
  bench.registry->EndBookings();
  EXPECT_EQ(bench.links.removes, 0);
  EXPECT_EQ(other.removes, 0);
  EXPECT_TRUE(bench.Book(At("203.0.113.6")));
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
