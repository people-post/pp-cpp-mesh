#include "mesh/reach/PeerReachCoordinator.h"
#include "mesh/host/ChatPeerLinks.h"

#include "mesh/reach/MeshReachPorts.h"
#include "common/ThreadExecutor.h"

#include <atomic>
#include <chrono>
#include <gtest/gtest.h>

#include <set>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pp::mesh {
namespace {

constexpr const char* kPeer = "12D3KooWReachPeer";
constexpr const char* kPrivateMa = "/ip4/10.0.0.2/udp/1/p2p/12D3KooWReachPeer";
constexpr const char* kPublicMa = "/ip4/203.0.113.7/udp/1/p2p/12D3KooWReachPeer";

/** Dial registry fake; state is read on the reach's lane, so every access takes the lock. */
class FakeDialRegistry final : public IDialRegistry {
public:
  Roe<void> RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    std::lock_guard lock(mu);
    endpoints[peer_key] = multiaddr;
    booked.erase(peer_key);
    return {};
  }
  Roe<void> RegisterUnprovenEndpoints(const std::string& peer_key,
                                      const std::vector<std::string>& multiaddrs) override {
    std::lock_guard lock(mu);
    endpoints[peer_key] = multiaddrs.front();
    booked.erase(peer_key);
    unproven.insert(peer_key);
    return {};
  }
  /** Keys whose endpoint is booked behind (BookBehind): a dial tries it; it is not the key's own. */
  std::set<std::string> booked;
  bool IsDialableByOwnAddress(const std::string& peer_key) const override {
    std::lock_guard lock(mu);
    return endpoints.count(peer_key) > 0 && booked.count(peer_key) == 0;
  }
  std::optional<std::string> HeldMultiaddr(const std::string& peer_key) const override {
    std::lock_guard lock(mu);
    if (auto it = endpoints.find(peer_key); it != endpoints.end() && booked.count(peer_key) == 0) {
      return it->second;
    }
    return std::nullopt;
  }
  /** Keys registered unproved (another's word, or a copy of what the book held). */
  std::set<std::string> unproven;
  bool IsDialable(const std::string& peer_key) const override {
    std::lock_guard lock(mu);
    return endpoints.count(peer_key) > 0;
  }
  bool AllowsDirect(const std::string& peer_key) const override {
    std::lock_guard lock(mu);
    return outside_audience.count(peer_key) == 0;
  }
  /** Peers outside the host's direct-connections audience. */
  std::unordered_set<std::string> outside_audience;
  bool IsConnected(const std::string& peer_key) const override {
    std::lock_guard lock(mu);
    return connected.count(peer_key) > 0;
  }
  bool IsConnectedDirect(const std::string& peer_key) const override {
    std::lock_guard lock(mu);
    return connected.count(peer_key) > 0 && carrier_only.count(peer_key) == 0;
  }
  bool IsConnectedPunched(const std::string& peer_key) const override {
    std::lock_guard lock(mu);
    return links_punched && connected.count(peer_key) > 0 && carrier_only.count(peer_key) == 0;
  }
  /** The links that connect are the punch's (Amp marks them Punched: a punch toward the peer was under way). */
  bool links_punched = false;
  void EnsureAssociation(const std::string& peer_key, IChatPeerLinks::LinkCb on_done) override {
    ensure_calls.fetch_add(1);
    bool ok = false;
    {
      std::lock_guard lock(mu);
      if (ensure_hangs) {
        held = std::move(on_done); // no answer: it answers when aborted
        return;
      }
      ok = ensure_connects || ensure_answers_unconnected;
      if (ensure_connects) {
        connected.insert(peer_key);
      } else if (!ok && forget_on_miss) {
        endpoints.erase(peer_key);
      }
    }
    if (const int delay = miss_delay_ms.load(); !ok && delay > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(delay)); // a slow miss
    }
    on_done(ok ? IChatPeerLinks::LinkRoe()
               : IChatPeerLinks::LinkRoe(IChatPeerLinks::Failure::Of(miss_code, "amp link: dial missed")));
  }
  void EnsureAssociation(const std::string& peer_key, const PeerReachRole role,
                         IChatPeerLinks::LinkCb on_done) override {
    {
      std::lock_guard lock(mu);
      dial_roles.push_back(role);
    }
    EnsureAssociation(peer_key, std::move(on_done));
  }
  /** The role each dial was asked for, in order. */
  std::vector<PeerReachRole> dial_roles;
  /** A failing dial reports its miss this late (the coordinator's budget may be spent by then). */
  std::atomic<int> miss_delay_ms{0};
  std::optional<std::string> PreferredMultiaddr(const std::string& peer_key) const override {
    std::lock_guard lock(mu);
    if (auto it = endpoints.find(peer_key); it != endpoints.end()) {
      return it->second;
    }
    return std::nullopt;
  }
  void ClearDialBackoff(const std::string& /*peer_key*/) override { clear_backoff_calls.fetch_add(1); }
  void AbortInflightDial(const std::string& /*peer_key*/) override {
    abort_calls.fetch_add(1);
    IChatPeerLinks::LinkCb aborted;
    {
      std::lock_guard lock(mu);
      aborted = std::move(held);
    }
    if (aborted) {
      aborted(IChatPeerLinks::Failure::Of(IChatPeerLinks::Err::Generic, "amp link: dial aborted"));
    }
  }
  void DropLink(const std::string& peer_key) override {
    drop_calls.fetch_add(1);
    std::lock_guard lock(mu);
    connected.erase(peer_key);
  }
  void ClearPeerCircuitHop(const std::string& peer_key) override {
    std::lock_guard lock(mu);
    circuit_hops.erase(peer_key);
  }
  bool HasPeerCircuitHop(const std::string& peer_key) const override {
    std::lock_guard lock(mu);
    return circuit_hops.count(peer_key) > 0;
  }

  void Connect(const std::string& key, bool carrier = false, bool hop = false) {
    std::lock_guard lock(mu);
    connected.insert(key);
    if (carrier) {
      carrier_only.insert(key);
    }
    if (hop) {
      circuit_hops.insert(key);
    }
  }

  mutable std::mutex mu;
  std::unordered_map<std::string, std::string> endpoints;
  std::unordered_set<std::string> connected;
  std::unordered_set<std::string> carrier_only;
  std::unordered_set<std::string> circuit_hops;
  bool ensure_connects = false;
  /** Dials get no answer until aborted. */
  bool ensure_hangs = false;
  IChatPeerLinks::LinkCb held;
  /** What a missed dial reports. */
  IChatPeerLinks::Err miss_code = IChatPeerLinks::Err::DialInBackoff;
  /** A missed dial's key leaves the book (as a full dial book lets a key go). */
  bool forget_on_miss = false;
  /** Dials answer ok with no link Connected (a handshake that ended without one). */
  bool ensure_answers_unconnected = false;
  std::atomic<int> ensure_calls{0};
  std::atomic<int> clear_backoff_calls{0};
  std::atomic<int> drop_calls{0};
  std::atomic<int> abort_calls{0};
};

class FakeCircuitReach final : public ICircuitHopReach {
public:
  explicit FakeCircuitReach(FakeDialRegistry& dial) : dial_(dial) {}

  CircuitReachRoe TryEnsureHopReachable(const std::string& /*hop*/) override { return {}; }
  CircuitReachRoe TryEnsurePeerReachable(const std::string& /*peer*/) override {
    return CircuitReachFailure::Of(CircuitReachErr::Generic, "sync not used");
  }
  void TryEnsurePeerReachableAsync(const std::string& peer_key, CircuitReachDone on_done,
                                   const bool allow_circuit) override {
    calls.fetch_add(1);
    last_allow_circuit.store(allow_circuit);
    if (connects) {
      // A circuit (allowed) lands a relayed link; punch-only lands a direct one.
      dial_.Connect(peer_key, /*carrier=*/allow_circuit, /*hop=*/allow_circuit);
      on_done({});
      return;
    }
    on_done(CircuitReachFailure::Of(CircuitReachErr::TargetNotReserved, "circuit hop reach failed"));
  }

  void TryEnsureCircuitOnlyAsync(const std::string& peer_key, CircuitReachDone on_done,
                                 std::vector<std::string> /*advertised_relays*/) override {
    circuit_only_calls.fetch_add(1);
    if (connects) {
      dial_.Connect(peer_key, /*carrier=*/true, /*hop=*/true);
      on_done({});
      return;
    }
    on_done(CircuitReachFailure::Of(CircuitReachErr::TargetNotReserved, "circuit hop reach failed"));
  }
  void TryUpgradeToDirectAsync(const std::string& /*peer_key*/, CircuitReachDone on_done) override {
    upgrade_calls.fetch_add(1);
    on_done({});
  }

  /** Steps that may punch (TryEnsurePeerReachable…). */
  std::atomic<int> calls{0};
  /** The circuit alone (TryEnsureCircuitOnly…): never a punch. */
  std::atomic<int> circuit_only_calls{0};
  std::atomic<int> upgrade_calls{0};
  std::atomic<bool> last_allow_circuit{false};
  bool connects = true;
  std::vector<std::string> last_advertised; // read after the reach settles
  std::string last_in_band;                 // likewise
  std::optional<PeerReachRole> last_role;   // likewise

  void TryEnsurePeerReachableWithAsync(const std::string& peer_key, CircuitReachDone on_done, const bool allow_circuit,
                                       CircuitReachHints hints) override {
    last_in_band = hints.last_in_band;
    last_role = hints.role;
    // The interface's own forward: what a reach that does not override this gets.
    ICircuitHopReach::TryEnsurePeerReachableWithAsync(peer_key, std::move(on_done), allow_circuit, std::move(hints));
  }

  void TryEnsurePeerReachableViaAsync(const std::string& peer_key, CircuitReachDone on_done, const bool allow_circuit,
                                      std::vector<std::string> advertised_relays) override {
    last_advertised = std::move(advertised_relays);
    TryEnsurePeerReachableAsync(peer_key, std::move(on_done), allow_circuit);
  }

private:
  FakeDialRegistry& dial_;
};

class PeerReachCoordinatorTest : public ::testing::Test {
protected:
  void SetUp() override {
    // The mesh's io lane in the product; a thread of its own here.
    lane_ = std::make_shared<pp::ThreadExecutor>();
    dial_ = std::make_unique<FakeDialRegistry>();
    circuit_ = std::make_unique<FakeCircuitReach>(*dial_);
    reach_ = std::make_unique<PeerReachCoordinator>(PeerReachPorts{dial_.get(), circuit_.get(), lane_});
    reach_->SetDialBudgetMsForTest(300);
  }

  void TearDown() override {
    reach_->CancelAll();
    lane_->Stop(); // joined: no step runs past here
    reach_.reset();
    circuit_.reset();
    dial_.reset();
  }

  struct Outcome {
    std::mutex mu;
    std::atomic<bool> done{false};
    std::optional<PeerReachCoordinator::ReachRoe> result;
  };

  std::shared_ptr<Outcome> Run(PeerReachRequest req) {
    auto out = std::make_shared<Outcome>();
    last_id_ = reach_->Ensure(std::move(req), [out](PeerReachCoordinator::ReachRoe r) {
      std::lock_guard lock(out->mu);
      out->result = std::move(r);
      out->done.store(true, std::memory_order_release);
    });
    return out;
  }

  static bool WaitDone(const std::shared_ptr<Outcome>& out, std::chrono::milliseconds budget) {
    const auto until = std::chrono::steady_clock::now() + budget;
    while (!out->done.load(std::memory_order_acquire)) {
      if (std::chrono::steady_clock::now() >= until) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
  }

  /** What a reach's dials found (DialsSeen::none_booked), whatever its answer; none if it does not end in 30 s. */
  std::optional<bool> NoneBooked() {
    auto seen = std::make_shared<std::promise<bool>>();
    auto told = seen->get_future();
    (void)reach_->Ensure(Request(),
                         [seen](PeerReachCoordinator::ReachRoe /*answer*/, PeerReachCoordinator::DialsSeen dials) {
                           seen->set_value(dials.none_booked);
                         });
    if (told.wait_for(std::chrono::seconds(30)) != std::future_status::ready) {
      return std::nullopt;
    }
    return told.get();
  }

  static PeerReachRequest Request(PeerReachMode mode = PeerReachMode::Reach) {
    PeerReachRequest r;
    r.keys = {kPeer};
    r.mode = mode;
    return r;
  }

  std::shared_ptr<pp::ThreadExecutor> lane_;
  std::unique_ptr<FakeDialRegistry> dial_;
  std::unique_ptr<FakeCircuitReach> circuit_;
  std::unique_ptr<PeerReachCoordinator> reach_;
  PeerReachId last_id_ = 0;
};

TEST_F(PeerReachCoordinatorTest, ConnectedLinkIsReusedWithoutDial) {
  dial_->Connect(kPeer);
  auto out = Run(Request());
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(5)));
  ASSERT_TRUE(*out->result);
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Direct);
  EXPECT_TRUE((*out->result)->reused_link);
  EXPECT_EQ(dial_->ensure_calls.load(), 0);
  EXPECT_EQ(circuit_->calls.load(), 0);
}

// The disclosure gate's mode (v12): ExistingLinkOnly takes a link that is up, or nothing — no dial, circuit or punch,
// even with an address registered (a peer outside the audience).
TEST_F(PeerReachCoordinatorTest, ExistingLinkOnlyNeverDials) {
  dial_->endpoints[kPeer] = kPublicMa;
  dial_->ensure_connects = true;
  auto missed = Run(Request(PeerReachMode::ExistingLinkOnly));
  ASSERT_TRUE(WaitDone(missed, std::chrono::seconds(5)));
  ASSERT_FALSE(*missed->result);
  EXPECT_EQ(missed->result->error().GetCode(), PeerReachCoordinator::Err::NoEndpoint);
  EXPECT_EQ(dial_->ensure_calls.load(), 0);
  EXPECT_EQ(circuit_->calls.load(), 0);

  dial_->Connect(kPeer, /*carrier=*/true);
  auto reused = Run(Request(PeerReachMode::ExistingLinkOnly));
  ASSERT_TRUE(WaitDone(reused, std::chrono::seconds(5)));
  ASSERT_TRUE(*reused->result) << reused->result->error().message;
  EXPECT_TRUE((*reused->result)->reused_link);
  EXPECT_EQ((*reused->result)->kind, PeerLinkKind::Relayed);
  EXPECT_EQ(dial_->ensure_calls.load(), 0);
}

// A peer outside the host's direct-connections audience, asked for with the plain Reach mode and an address to dial:
// the reach starts no dial and no punch, builds the circuit alone, and settles on the relayed link.
TEST_F(PeerReachCoordinatorTest, APlainReachTowardAPeerOutsideTheAudienceGetsARelayedLinkAndNoDirectOne) {
  dial_->endpoints[kPeer] = kPublicMa;
  dial_->ensure_connects = true;
  dial_->outside_audience.insert(kPeer);
  auto req = Request();
  req.race_circuit = true;
  auto out = Run(req);
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(5)));
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Relayed);
  EXPECT_EQ(dial_->ensure_calls.load(), 0) << "a direct dial started";
  EXPECT_EQ(circuit_->calls.load(), 0) << "a step that punches started";
  EXPECT_EQ(circuit_->circuit_only_calls.load(), 1);
  EXPECT_FALSE(dial_->IsConnectedDirect(kPeer));
}

// Await toward such a peer, with punching allowed by the call's policy: it waits for the peer's circuit and starts no
// punch and no dial.
TEST_F(PeerReachCoordinatorTest, AnAwaitTowardAPeerOutsideTheAudienceStartsNoPunch) {
  dial_->endpoints[kPeer] = kPublicMa;
  dial_->ensure_connects = true;
  dial_->outside_audience.insert(kPeer);
  auto req = Request(PeerReachMode::Await);
  req.allow_punch = true;
  auto out = Run(req);
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(30)));
  ASSERT_FALSE(*out->result) << "nothing came: the peer's circuit is its own";
  EXPECT_EQ(dial_->ensure_calls.load(), 0) << "a direct dial started";
  EXPECT_EQ(circuit_->calls.load(), 0) << "a punch started";
  EXPECT_EQ(circuit_->circuit_only_calls.load(), 0);
}

// A fresh link toward such a peer: the stale link goes, and the reach redials nothing; the circuit is the way.
TEST_F(PeerReachCoordinatorTest, AFreshLinkTowardAPeerOutsideTheAudienceDropsTheStaleLinkAndRedialsNothing) {
  dial_->Connect(kPeer);
  dial_->endpoints[kPeer] = kPublicMa;
  dial_->ensure_connects = true;
  dial_->outside_audience.insert(kPeer);
  auto req = Request();
  req.fresh_link = true;
  auto out = Run(req);
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(5)));
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_EQ(dial_->drop_calls.load(), 1);
  EXPECT_EQ(dial_->ensure_calls.load(), 0) << "a direct redial started";
  EXPECT_EQ(circuit_->circuit_only_calls.load(), 1);
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Relayed);
}

// A link that is up toward such a peer (it dialled in) settles the reach as it is: nothing is started.
TEST_F(PeerReachCoordinatorTest, ALinkThatIsUpTowardAPeerOutsideTheAudienceSettlesTheReach) {
  dial_->Connect(kPeer);
  dial_->outside_audience.insert(kPeer);
  auto out = Run(Request());
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(5)));
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_TRUE((*out->result)->reused_link);
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Direct);
  EXPECT_EQ(dial_->ensure_calls.load(), 0);
  EXPECT_EQ(circuit_->circuit_only_calls.load(), 0);
}

// A reach for a third party (a relay, store, node, seed or hop) is not held by the audience: toward one outside it,
// the reach dials as any reach, and asks the dial registry for it as a ThirdParty.
TEST_F(PeerReachCoordinatorTest, AReachForAThirdPartyOutsideTheAudienceDialsAsAnyReach) {
  dial_->endpoints[kPeer] = kPublicMa;
  dial_->ensure_connects = true;
  dial_->outside_audience.insert(kPeer);
  auto req = Request();
  req.role = PeerReachRole::ThirdParty;
  auto out = Run(req);
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(5)));
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Direct);
  EXPECT_GE(dial_->ensure_calls.load(), 1);
  std::lock_guard lock(dial_->mu);
  EXPECT_EQ(dial_->dial_roles, std::vector<PeerReachRole>(dial_->dial_roles.size(), PeerReachRole::ThirdParty));
  EXPECT_FALSE(dial_->dial_roles.empty());
}

// Its circuit step carries the role too: the punch after a circuit miss goes toward it as a ThirdParty
// (CircuitReachHints::role); a reach with no role says Peer.
TEST_F(PeerReachCoordinatorTest, AReachsCircuitStepCarriesItsRole) {
  auto req = Request();
  req.role = PeerReachRole::ThirdParty;
  auto out = Run(req);
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(5)));
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_EQ(circuit_->last_role, PeerReachRole::ThirdParty);

  dial_->DropLink(kPeer);
  auto peer = Run(Request());
  ASSERT_TRUE(WaitDone(peer, std::chrono::seconds(5)));
  ASSERT_TRUE(*peer->result) << peer->result->error().message;
  EXPECT_EQ(circuit_->last_role, PeerReachRole::Peer);
}

// A direct upgrade toward such a peer is refused as OutsideAudience, and no upgrade punch starts.
TEST_F(PeerReachCoordinatorTest, ADirectUpgradeTowardAPeerOutsideTheAudienceIsRefused) {
  dial_->outside_audience.insert(kPeer);
  auto answer = std::make_shared<std::promise<PeerReachCoordinator::UpgradeRoe>>();
  reach_->UpgradeToDirect(kPeer, [answer](PeerReachCoordinator::UpgradeRoe r) { answer->set_value(std::move(r)); });
  auto future = answer->get_future();
  ASSERT_EQ(future.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  const auto refused = future.get();
  ASSERT_FALSE(refused);
  EXPECT_EQ(refused.error().GetCode(), PeerReachCoordinator::Err::OutsideAudience) << refused.error().message;
  EXPECT_EQ(circuit_->upgrade_calls.load(), 0);

  dial_->outside_audience.clear();
  auto inside = std::make_shared<std::promise<PeerReachCoordinator::UpgradeRoe>>();
  reach_->UpgradeToDirect(kPeer, [inside](PeerReachCoordinator::UpgradeRoe r) { inside->set_value(std::move(r)); });
  auto upgraded = inside->get_future();
  ASSERT_EQ(upgraded.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  EXPECT_TRUE(upgraded.get());
  EXPECT_EQ(circuit_->upgrade_calls.load(), 1);
}

// The dial registry speaks the mesh's own types (v12); the chat port's names are the same types.
static_assert(std::is_same_v<IChatPeerLinks::LinkCb, DialCb>);
static_assert(std::is_same_v<IChatPeerLinks::Err, DialErr>);
static_assert(std::is_same_v<IChatPeerLinks::Failure, DialFailure>);
static_assert(std::is_same_v<IChatPeerLinks::LinkRoe, DialRoe>);

// Dogfood 2026-09-24: a relay-carrier-only link reads "connected" but is not direct.
TEST_F(PeerReachCoordinatorTest, CarrierOnlyLinkIsRelayed) {
  dial_->Connect(kPeer, /*carrier=*/true);
  auto out = Run(Request());
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(5)));
  ASSERT_TRUE(*out->result);
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Relayed);
}

// A stale "connected" link must be redialed, not reused.
TEST_F(PeerReachCoordinatorTest, FreshLinkRedialsInsteadOfReusing) {
  dial_->Connect(kPeer);
  dial_->endpoints[kPeer] = kPublicMa;
  dial_->ensure_connects = true;
  auto req = Request();
  req.fresh_link = true;
  auto out = Run(req);
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(5)));
  ASSERT_TRUE(*out->result);
  EXPECT_FALSE((*out->result)->reused_link);
  EXPECT_EQ(dial_->drop_calls.load(), 1) << "stale link dropped before redial";
  EXPECT_GE(dial_->ensure_calls.load(), 1);
}

TEST_F(PeerReachCoordinatorTest, PublicPreferredDialsDirect) {
  dial_->endpoints[kPeer] = kPublicMa;
  dial_->ensure_connects = true;
  auto out = Run(Request());
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(5)));
  ASSERT_TRUE(*out->result);
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Direct);
  EXPECT_EQ(circuit_->calls.load(), 0);
}

// A dial that lands on the way a punch opened (Amp marks the link Punched) settles the reach Punched, not Direct:
// calls and the reach's memory read the kind (the mesh's lab, L2).
TEST_F(PeerReachCoordinatorTest, ADialThatLandsOnAPunchedLinkIsPunched) {
  dial_->endpoints[kPeer] = kPublicMa;
  dial_->ensure_connects = true;
  dial_->links_punched = true;
  auto out = Run(Request());
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(5)));
  ASSERT_TRUE(*out->result);
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Punched);
}

// A dial miss re-dials within budget, then pivots to a circuit (Reach builds one).
TEST_F(PeerReachCoordinatorTest, ReachPivotsToCircuitAfterDialBudget) {
  dial_->endpoints[kPeer] = kPublicMa;
  auto out = Run(Request(PeerReachMode::Reach));
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(10)));
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Relayed);
  EXPECT_GE(dial_->ensure_calls.load(), 1);
  EXPECT_GE(dial_->clear_backoff_calls.load(), 1) << "a dial miss clears backoff for the next try";
  EXPECT_TRUE(circuit_->last_allow_circuit.load());
}

// macOS CI: the dial's last miss landed with the budget spent, and the poll that should pivot ran
// past the deadline — which failed the reach without ever trying the circuit. A spent budget with
// no circuit tried yet pivots, however late the poll runs.
TEST_F(PeerReachCoordinatorTest, MissAfterTheBudgetStillPivotsToCircuit) {
  dial_->endpoints[kPeer] = kPublicMa;
  dial_->miss_delay_ms = 400; // past the 300 ms test budget
  auto out = Run(Request(PeerReachMode::Reach));
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(10)));
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Relayed);
  EXPECT_EQ(circuit_->calls.load(), 1);
}

// H010 (the hard lab's COLD-DIRTY reach, promoted down): once the seed park lands, the reacher
// skips the private Preferred dial — it would share the UDP the park needs — and goes to the circuit.
TEST_F(PeerReachCoordinatorTest, ReachSkipsPrivateDialAfterASuccessfulSeedPark) {
  std::atomic<int> parks{0};
  reach_->SetSeedParkAwait([&parks](std::function<void(bool)> done, int /*timeout_ms*/) {
    parks.fetch_add(1);
    done(true);
  });
  dial_->endpoints[kPeer] = kPrivateMa;
  auto out = Run(Request(PeerReachMode::Reach));
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(10)));
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_GE(parks.load(), 1) << "park before the private dial (and again before the circuit)";
  EXPECT_EQ(dial_->ensure_calls.load(), 0) << "the private Preferred was dialed after the park";
  EXPECT_TRUE(circuit_->last_allow_circuit.load());
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Relayed);
}

// A park that times out does not count as parked (88e16f5c): the reacher still tries the dial.
TEST_F(PeerReachCoordinatorTest, ReachStillDialsPrivateWhenTheSeedParkFails) {
  reach_->SetSeedParkAwait([](std::function<void(bool)> done, int /*timeout_ms*/) { done(false); });
  dial_->endpoints[kPeer] = kPrivateMa;
  auto out = Run(Request(PeerReachMode::Reach));
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(10)));
  EXPECT_GE(dial_->ensure_calls.load(), 1);
}

// The seed is down (app lab seed_down): the park before the private dial waits out its timeout. The
// peer connecting meanwhile (its dial landed inbound) ends the reach then, not when the park gives up.
TEST_F(PeerReachCoordinatorTest, APeerConnectingDuringTheSeedParkSettlesTheReach) {
  std::mutex park_mu;
  std::function<void(bool)> park_done;
  reach_->SetSeedParkAwait([&](std::function<void(bool)> done, int /*timeout_ms*/) {
    std::lock_guard lock(park_mu);
    park_done = std::move(done); // a park that has not answered yet
  });
  reach_->SetDialBudgetMsForTest(10000);
  dial_->endpoints[kPeer] = kPrivateMa;
  for (const PeerReachMode mode : {PeerReachMode::Reach, PeerReachMode::Await}) {
    dial_->connected.clear();
    auto out = Run(Request(mode));
    std::thread peer([this] {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      dial_->Connect(kPeer);
    });
    const bool done = WaitDone(out, std::chrono::seconds(2));
    peer.join();
    ASSERT_TRUE(done) << "still waiting on the seed park";
    ASSERT_TRUE(*out->result) << out->result->error().message;
    EXPECT_EQ((*out->result)->kind, PeerLinkKind::Direct);
    EXPECT_EQ(dial_->ensure_calls.load(), 0) << "nothing dialed while the park held the socket";
    std::function<void(bool)> late;
    {
      std::lock_guard lock(park_mu);
      late = std::move(park_done);
    }
    if (late) {
      late(false); // the park gives up afterwards: harmless
    }
  }
}

// A peer whose private Preferred is on our /24 is dialed before the seed park: no seed needed,
// and a gone seed no longer holds the dial for the whole park.
TEST_F(PeerReachCoordinatorTest, ReachDialsASameLanPeerBeforeTheSeedPark) {
  std::atomic<int> parks{0};
  reach_->SetSeedParkAwait([&parks](std::function<void(bool)> /*done*/, int /*timeout_ms*/) {
    parks.fetch_add(1); // a park that never answers (the seed is gone)
  });
  reach_->SetDeps(PeerReachPorts{dial_.get(), circuit_.get(), lane_, [] {
                                   return std::vector<std::string>{"/ip4/10.0.0.9/udp/5/adp/2/p2p/12D3KooWSelf"};
                                 }});
  reach_->SetDialBudgetMsForTest(10000);
  dial_->endpoints[kPeer] = kPrivateMa;
  dial_->ensure_connects = true;
  auto out = Run(Request());
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(1))) << "waiting on the seed park";
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Direct);
  EXPECT_EQ(parks.load(), 0);
  EXPECT_EQ(dial_->ensure_calls.load(), 1);
}

// Two homes on the same private /24: the "LAN" dial gets no answer — abandoned after a moment,
// then the reach parks and goes on as before.
TEST_F(PeerReachCoordinatorTest, ASameLanDialWithNoAnswerIsAbandonedForThePark) {
  std::atomic<int> parks{0};
  std::atomic<int> dials_when_parked{-1};
  reach_->SetSeedParkAwait([&](std::function<void(bool)> done, int /*timeout_ms*/) {
    if (parks.fetch_add(1) == 0) {
      dials_when_parked.store(dial_->ensure_calls.load());
    }
    done(true);
  });
  reach_->SetDeps(PeerReachPorts{dial_.get(), circuit_.get(), lane_, [] {
                                   return std::vector<std::string>{"/ip4/10.0.0.9/udp/5/adp/2/p2p/12D3KooWSelf"};
                                 }});
  reach_->SetDialBudgetMsForTest(10000);
  dial_->endpoints[kPeer] = kPrivateMa;
  dial_->ensure_hangs = true;
  auto out = Run(Request());
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(5)));
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Relayed) << "parked, then the circuit";
  EXPECT_EQ(dials_when_parked.load(), 1) << "the LAN dial, abandoned before the park";
  EXPECT_GE(dial_->abort_calls.load(), 1);
  EXPECT_EQ(dial_->ensure_calls.load(), 1) << "after the park, the private Preferred is skipped";
}

// A private Preferred on another subnet parks first, as before.
TEST_F(PeerReachCoordinatorTest, APrivatePeerOffOurSubnetParksFirst) {
  std::atomic<int> parks{0};
  reach_->SetSeedParkAwait([&parks](std::function<void(bool)> done, int /*timeout_ms*/) {
    parks.fetch_add(1);
    done(true);
  });
  reach_->SetDeps(PeerReachPorts{dial_.get(), circuit_.get(), lane_, [] {
                                   return std::vector<std::string>{"/ip4/10.0.1.9/udp/5/adp/2/p2p/12D3KooWSelf"};
                                 }});
  dial_->endpoints[kPeer] = kPrivateMa;
  dial_->ensure_connects = true;
  auto out = Run(Request());
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(5)));
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_GE(parks.load(), 1);
  EXPECT_EQ(dial_->ensure_calls.load(), 0) << "parked: the private Preferred is skipped";
}

// The same while the park before the circuit runs (the private dial missed): nothing is bridging yet.
TEST_F(PeerReachCoordinatorTest, APeerConnectingDuringTheParkBeforeTheCircuitSettlesTheReach) {
  std::mutex park_mu;
  std::function<void(bool)> park_done;
  std::atomic<int> parks{0};
  reach_->SetSeedParkAwait([&](std::function<void(bool)> done, int /*timeout_ms*/) {
    if (parks.fetch_add(1) == 0) {
      done(false); // the park before the private dial: the seed is gone
      return;
    }
    std::lock_guard lock(park_mu);
    park_done = std::move(done); // the park before the circuit has not answered yet
  });
  dial_->endpoints[kPeer] = kPrivateMa; // the dial misses (ensure_connects is false)
  auto out = Run(Request(PeerReachMode::Reach));
  std::thread peer([this, &parks] {
    while (parks.load() < 2) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    dial_->Connect(kPeer);
  });
  const bool done = WaitDone(out, std::chrono::seconds(3));
  peer.join();
  ASSERT_TRUE(done) << "still waiting on the seed park";
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_EQ(circuit_->calls.load(), 0) << "no bridge started after the reach settled";
  std::function<void(bool)> late;
  {
    std::lock_guard lock(park_mu);
    late = std::move(park_done);
  }
  if (late) {
    late(true); // the park answers afterwards: the circuit is not started for a settled reach
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_EQ(circuit_->calls.load(), 0);
}

// Dogfood ae4900eb / 39412f / 072a7425: the awaiting side never dials a private Preferred and
// never builds its own circuit — it punches and waits for the reacher.
TEST_F(PeerReachCoordinatorTest, AwaitSkipsPrivateDialAndPunchesOnly) {
  dial_->endpoints[kPeer] = kPrivateMa;
  auto out = Run(Request(PeerReachMode::Await));
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(10)));
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_EQ(dial_->ensure_calls.load(), 0);
  EXPECT_EQ(circuit_->calls.load(), 1);
  EXPECT_FALSE(circuit_->last_allow_circuit.load());
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Punched);
}

// A mobile pair's awaiting side does not punch — it waits for the peer's circuit to land.
TEST_F(PeerReachCoordinatorTest, AwaitWithoutPunchWaitsForThePeersCircuit) {
  dial_->endpoints[kPeer] = kPrivateMa;
  auto req = Request(PeerReachMode::Await);
  req.allow_punch = false;
  auto out = Run(req);
  // Inside this fixture's shortened await budget (300 ms; production extends it past the peer's
  // dial overlap + circuit budget): the offerer's circuit arrives while we wait, unpunched.
  std::thread peer([this] {
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    dial_->Connect(kPeer, /*carrier=*/true, /*hop=*/true);
  });
  const bool done = WaitDone(out, std::chrono::seconds(10));
  peer.join();
  ASSERT_TRUE(done);
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_EQ(circuit_->calls.load(), 0) << "no punch";
  EXPECT_EQ(dial_->ensure_calls.load(), 0);
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Relayed);
}

// H013: a call's answerer waits for the caller's circuit past the usual budget — the caller only
// starts once our call accept crossed its inbox.
TEST_F(PeerReachCoordinatorTest, AnAwaitsHoldKeepsWaitingForThePeer) {
  dial_->endpoints[kPeer] = kPrivateMa;
  auto req = Request(PeerReachMode::Await);
  req.allow_punch = false;
  req.await_hold_ms = 1500; // the fixture's dial budget is 300 ms
  const auto began = std::chrono::steady_clock::now();
  auto out = Run(req);
  std::thread peer([this] {
    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    dial_->Connect(kPeer, /*carrier=*/true, /*hop=*/true);
  });
  const bool done = WaitDone(out, std::chrono::seconds(10));
  peer.join();
  ASSERT_TRUE(done);
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_GE(std::chrono::steady_clock::now() - began, std::chrono::milliseconds(850)) << "still waiting at 900 ms";
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Relayed);
}

TEST_F(PeerReachCoordinatorTest, AnAwaitsHoldEndsWhenNobodyComes) {
  dial_->endpoints[kPeer] = kPrivateMa;
  auto req = Request(PeerReachMode::Await);
  req.allow_punch = false;
  req.await_hold_ms = 700;
  const auto began = std::chrono::steady_clock::now();
  auto out = Run(req);
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(10)));
  EXPECT_FALSE(*out->result);
  const auto took = std::chrono::steady_clock::now() - began;
  EXPECT_GE(took, std::chrono::milliseconds(650));
  EXPECT_LT(took, std::chrono::seconds(5));
}

// H013: the relays the peer advertised reach the circuit, which tries them first.
TEST_F(PeerReachCoordinatorTest, AdvertisedRelaysReachTheCircuit) {
  dial_->endpoints[kPeer] = kPrivateMa;
  auto req = Request(PeerReachMode::Reach);
  req.advertised_relays = {"QmRelayB", "QmRelayA"};
  auto out = Run(req);
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(10)));
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_EQ(circuit_->last_advertised, (std::vector<std::string>{"QmRelayB", "QmRelayA"}));
  EXPECT_TRUE(circuit_->last_in_band.empty());
}

// docs/DHT.md § 8.4: the relay a reach ranks last in its band reaches the circuit beside the advertised ones; a circuit
// reach that knows only the older call still gets those.
TEST_F(PeerReachCoordinatorTest, ARelayLastInItsBandReachesTheCircuit) {
  dial_->endpoints[kPeer] = kPrivateMa;
  auto req = Request(PeerReachMode::Reach);
  req.advertised_relays = {"QmRelayB", "QmRelayA"};
  req.relay_last_in_band = "QmRelayB";
  auto out = Run(req);
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(10)));
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_EQ(circuit_->last_in_band, "QmRelayB");
  EXPECT_EQ(circuit_->last_advertised, (std::vector<std::string>{"QmRelayB", "QmRelayA"}));
}

// TX-only escalate: exclude_direct builds a circuit even from Await and over a connected link.
TEST_F(PeerReachCoordinatorTest, ExcludeDirectForcesCircuit) {
  dial_->Connect(kPeer);
  dial_->endpoints[kPeer] = kPublicMa;
  auto req = Request(PeerReachMode::Await);
  req.exclude_direct = true;
  auto out = Run(req);
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(10)));
  ASSERT_TRUE(*out->result) << out->result->error().message;
  EXPECT_EQ(circuit_->calls.load(), 1);
  EXPECT_TRUE(circuit_->last_allow_circuit.load());
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Relayed);
  EXPECT_FALSE((*out->result)->reused_link);
}

// The reacher's own circuit missed, then the peer's relay link landed. The reacher waits the
// peer-dial overlap for it (as the awaiting side does) instead of failing on its spent dial budget.
TEST_F(PeerReachCoordinatorTest, ReachWaitsForThePeersLinkAfterItsCircuitMisses) {
  dial_->endpoints[kPeer] = kPublicMa;
  circuit_->connects = false;
  auto out = Run(Request(PeerReachMode::Reach));
  std::thread peer([this, out] {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (circuit_->calls.load() == 0 && std::chrono::steady_clock::now() < until) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    // Inside the fixture's shortened peer window (300 ms; production waits kPeerDialOverlapMs).
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    dial_->Connect(kPeer, /*carrier=*/true, /*hop=*/true);
  });
  const bool done = WaitDone(out, std::chrono::seconds(10));
  peer.join();
  ASSERT_TRUE(done);
  ASSERT_TRUE(*out->result) << "gave up at the circuit miss: " << out->result->error().message;
  EXPECT_EQ((*out->result)->kind, PeerLinkKind::Relayed);
  EXPECT_EQ(circuit_->calls.load(), 1);
}

// A relay standby (exclude_direct) whose circuit misses must fail — never "succeed" by dialing the
// peer directly: that only reaches the direct link the call is already on (hard-lab flip).
TEST_F(PeerReachCoordinatorTest, ExcludeDirectNeverSettlesOnADirectDial) {
  dial_->Connect(kPeer); // the call's direct link
  dial_->endpoints[kPeer] = kPublicMa;
  dial_->ensure_connects = true;
  circuit_->connects = false;
  auto req = Request(PeerReachMode::Reach);
  req.exclude_direct = true;
  auto out = Run(req);
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(10)));
  ASSERT_FALSE(*out->result) << "settled as " << PeerLinkKindName((*out->result)->kind);
  EXPECT_EQ(dial_->ensure_calls.load(), 0) << "no direct dial for a relay-only reach";
  EXPECT_EQ(circuit_->calls.load(), 1);
}

TEST_F(PeerReachCoordinatorTest, UnreachablePeerFailsWithLastError) {
  dial_->endpoints[kPeer] = kPublicMa;
  circuit_->connects = false;
  auto out = Run(Request(PeerReachMode::Reach));
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(30)));
  ASSERT_FALSE(*out->result);
  EXPECT_EQ(out->result->error().GetCode(), PeerReachCoordinator::Err::CircuitFailed) << "the circuit ran last";
  EXPECT_FALSE(out->result->error().message.empty());
}

// Beside its answer, a reach tells whether its dials found the peer's key out of the dial book
// (DialsSeen::none_booked): no key was booked when it was to dial, or its dial was answered EndpointNotRegistered. A
// dial that went out, answered any other way, says no, though a later one found the key gone.
TEST_F(PeerReachCoordinatorTest, AReachTellsWhetherItsDialsFoundTheKeyOutOfTheBook) {
  reach_->SetDeps({dial_.get(), nullptr, lane_}); // no circuit: each reach ends at its dial budget
  EXPECT_EQ(NoneBooked(), std::optional<bool>(true)) << "no key booked: nothing dialled";
  dial_->endpoints[kPeer] = kPublicMa;
  dial_->miss_code = IChatPeerLinks::Err::EndpointNotRegistered;
  EXPECT_EQ(NoneBooked(), std::optional<bool>(true)) << "the dial's own answer: not in the book";
  EXPECT_EQ(dial_->ensure_calls.load(), 1);
  dial_->miss_code = IChatPeerLinks::Err::TransportFailed;
  EXPECT_EQ(NoneBooked(), std::optional<bool>(false)) << "the dial went out";

  // The dial goes out and misses, its key leaves the book, and the redial finds none: one went out.
  reach_->SetDialBudgetMsForTest(4000);
  dial_->forget_on_miss = true;
  EXPECT_EQ(NoneBooked(), std::optional<bool>(false)) << "a dial went out before the key left";
  EXPECT_FALSE(dial_->IsDialable(kPeer));

  // No key booked as the reach starts; then one is, and its dial is still out when the reach ends: it went out.
  dial_->ensure_hangs = true;
  const int dials = dial_->ensure_calls.load();
  std::thread booked([this] {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    (void)dial_->RegisterEndpoint(kPeer, kPublicMa);
  });
  EXPECT_EQ(NoneBooked(), std::optional<bool>(false)) << "a dial still out went out";
  booked.join();
  EXPECT_EQ(dial_->ensure_calls.load(), dials + 1);

  // The same, and the dial is answered ok with no link Connected: it went out, though the reach ends without a link.
  dial_->ensure_hangs = false;
  dial_->ensure_answers_unconnected = true;
  {
    std::lock_guard lock(dial_->mu);
    dial_->endpoints.erase(kPeer);
  }
  const int before_ok = dial_->ensure_calls.load();
  std::thread booked_again([this] {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    (void)dial_->RegisterEndpoint(kPeer, kPublicMa);
  });
  EXPECT_EQ(NoneBooked(), std::optional<bool>(false)) << "a dial answered ok went out";
  booked_again.join();
  EXPECT_GT(dial_->ensure_calls.load(), before_ok);
}

// The same-LAN dial before the seed park is one of the reach's dials: answered EndpointNotRegistered, it found the key
// out of the book; answered any other way, it went out, though the key then left and nothing more was dialled.
TEST_F(PeerReachCoordinatorTest, ASameLanDialTellsWhetherItFoundTheKeyOutOfTheBook) {
  reach_->SetSeedParkAwait([](std::function<void(bool)> done, int /*timeout_ms*/) { done(true); });
  reach_->SetDeps(PeerReachPorts{dial_.get(), circuit_.get(), lane_, [] {
                                   return std::vector<std::string>{"/ip4/10.0.0.9/udp/5/adp/2/p2p/12D3KooWSelf"};
                                 }});
  dial_->endpoints[kPeer] = kPrivateMa; // the circuit after the park connects
  dial_->miss_code = IChatPeerLinks::Err::EndpointNotRegistered;
  EXPECT_EQ(NoneBooked(), std::optional<bool>(true)) << "the LAN dial's own answer: not in the book";
  EXPECT_EQ(dial_->ensure_calls.load(), 1) << "the LAN dial alone (after the park, the private Preferred is skipped)";

  dial_->DropLink(kPeer); // the circuit's link: the next reach reaches again
  dial_->miss_code = IChatPeerLinks::Err::TransportFailed;
  dial_->forget_on_miss = true;
  EXPECT_EQ(NoneBooked(), std::optional<bool>(false)) << "the LAN dial went out before the key left";
  EXPECT_EQ(dial_->ensure_calls.load(), 2);
  EXPECT_FALSE(dial_->IsDialable(kPeer));
}

// The direct dial's failure is the reach's when it ran last — callers branch on it (a transport
// failure: dial a fresh link next time), never on the text.
TEST_F(PeerReachCoordinatorTest, ADialFailureIsTheReachsCode) {
  reach_->SetDeps({dial_.get(), nullptr, lane_});
  dial_->endpoints[kPeer] = kPublicMa;
  dial_->miss_code = IChatPeerLinks::Err::TransportFailed;
  auto out = Run(Request(PeerReachMode::Reach));
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(10)));
  ASSERT_FALSE(*out->result);
  EXPECT_EQ(out->result->error().GetCode(), PeerReachCoordinator::Err::TransportFailed) << out->result->error().message;
}

TEST_F(PeerReachCoordinatorTest, CancelCompletesInlineOnce) {
  dial_->endpoints[kPeer] = kPublicMa; // never connects: dial misses, circuit stays pending
  circuit_->connects = false;
  std::atomic<int> completions{0};
  const PeerReachId id = reach_->Ensure(Request(), [&completions](PeerReachCoordinator::ReachRoe r) {
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().GetCode(), PeerReachCoordinator::Err::Cancelled);
    completions.fetch_add(1);
  });
  reach_->Cancel(id);
  EXPECT_EQ(completions.load(), 1) << "Cancel completes inline";
  reach_->Cancel(id);
  std::this_thread::sleep_for(std::chrono::milliseconds(600));
  EXPECT_EQ(completions.load(), 1) << "no second completion from queued steps";
}

TEST_F(PeerReachCoordinatorTest, MissingDialRegistryFails) {
  reach_->SetDeps({nullptr, circuit_.get(), lane_});
  auto out = Run(Request());
  ASSERT_TRUE(WaitDone(out, std::chrono::seconds(5)));
  ASSERT_FALSE(*out->result);
  EXPECT_EQ(out->result->error().GetCode(), PeerReachCoordinator::Err::Unavailable);
}

TEST_F(PeerReachCoordinatorTest, NoLaneFailsAtOnce) {
  reach_->SetDeps({dial_.get(), circuit_.get(), nullptr});
  auto out = Run(Request());
  ASSERT_TRUE(out->done.load()) << "no mesh: completes inline";
  ASSERT_FALSE(*out->result);
  EXPECT_EQ(out->result->error().GetCode(), PeerReachCoordinator::Err::Unavailable);
}

// docs/THREADING.md, rule 4: a reach's steps and watchdog are timers on its lane, which the
// runtime drops as it stops. A new lane (mesh stopped / restarted) fails what is in flight instead
// of leaving it waiting on a timer that will never fire.
TEST_F(PeerReachCoordinatorTest, AnotherLaneFailsTheReachesInFlight) {
  reach_->SetDeps({dial_.get(), nullptr, lane_});
  auto out = Run(Request()); // nothing dialable or connected, no circuit: it polls out its budget
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  ASSERT_FALSE(out->done.load());
  auto other = std::make_shared<pp::ThreadExecutor>();
  reach_->SetDeps({dial_.get(), nullptr, other});
  ASSERT_TRUE(out->done.load()) << "failed inline by SetDeps";
  ASSERT_FALSE(*out->result);
  EXPECT_EQ(out->result->error().GetCode(), PeerReachCoordinator::Err::Unavailable);
  EXPECT_EQ(out->result->error().message, "mesh stopped");
  reach_->SetDeps({dial_.get(), circuit_.get(), lane_});
  other->Stop();
}

// --- Link-state operations ---------------------------------------------------------------

// Dogfood 7bd62: a stale account: alias looked dialable while the Connected link lived under the
// PeerId. Prefer the PeerId, teaching it the alias's Preferred multiaddr when needed.
TEST_F(PeerReachCoordinatorTest, PreferDialKeyCopiesAliasEndpointOntoPeerId) {
  dial_->endpoints["account:peer"] = kPublicMa;
  EXPECT_EQ(reach_->PreferDialKey("account:peer", kPeer), kPeer);
  std::lock_guard lock(dial_->mu);
  EXPECT_EQ(dial_->endpoints[kPeer], kPublicMa);
  EXPECT_EQ(dial_->unproven.count(kPeer), 1u) << "a copy proves nothing for the PeerId's key (PEER_REACH.md § 4.2a)";
}

TEST_F(PeerReachCoordinatorTest, PreferDialKeyPrefersDialablePeerId) {
  dial_->endpoints[kPeer] = kPrivateMa;
  dial_->endpoints["account:peer"] = kPublicMa;
  EXPECT_EQ(reach_->PreferDialKey("account:peer", kPeer), kPeer);
  std::lock_guard lock(dial_->mu);
  EXPECT_EQ(dial_->endpoints[kPeer], kPrivateMa) << "a dialable PeerId keeps its own endpoint";
}

// A PeerId booked alone has no address of its own: the alias's is copied onto it, as onto one with none.
TEST_F(PeerReachCoordinatorTest, PreferDialKeyCopiesAliasEndpointOntoAPeerIdBookedAlone) {
  dial_->endpoints[kPeer] = kPrivateMa;
  dial_->booked.insert(kPeer);
  dial_->endpoints["account:peer"] = kPublicMa;
  EXPECT_EQ(reach_->PreferDialKey("account:peer", kPeer), kPeer);
  std::lock_guard lock(dial_->mu);
  EXPECT_EQ(dial_->endpoints[kPeer], kPublicMa);
  EXPECT_EQ(dial_->unproven.count(kPeer), 1u);
}

// An alias booked alone has no address of its own to copy: the PeerId gets none from it.
TEST_F(PeerReachCoordinatorTest, PreferDialKeyCopiesNothingFromAnAliasBookedAlone) {
  dial_->endpoints["account:peer"] = kPublicMa;
  dial_->booked.insert("account:peer");
  (void)reach_->PreferDialKey("account:peer", kPeer);
  std::lock_guard lock(dial_->mu);
  EXPECT_EQ(dial_->endpoints.count(kPeer), 0u) << "a booked address is not the alias's to give";
}

TEST_F(PeerReachCoordinatorTest, PreferDialKeyUsesPeerIdWhenNeitherDialable) {
  EXPECT_EQ(reach_->PreferDialKey("account:peer", kPeer), kPeer);
  EXPECT_EQ(reach_->PreferDialKey("account:peer", ""), "account:peer");
}

TEST_F(PeerReachCoordinatorTest, ForgetPathClearsRelayHopAndBackoff) {
  dial_->Connect(kPeer, /*carrier=*/true, /*hop=*/true);
  ASSERT_TRUE(reach_->HasRelayHop(kPeer));
  reach_->ForgetPath(kPeer);
  EXPECT_FALSE(reach_->HasRelayHop(kPeer));
  EXPECT_EQ(dial_->clear_backoff_calls.load(), 1);
  EXPECT_TRUE(dial_->IsConnected(kPeer)) << "forgetting the path does not drop the link";
}

TEST_F(PeerReachCoordinatorTest, ReleasePeerAbortsDialAndDropsRelayHop) {
  dial_->Connect(kPeer, /*carrier=*/true, /*hop=*/true);
  reach_->ReleasePeer(kPeer);
  EXPECT_EQ(dial_->abort_calls.load(), 1);
  EXPECT_FALSE(reach_->HasRelayHop(kPeer));
}

TEST_F(PeerReachCoordinatorTest, AvailabilityFollowsDeps) {
  EXPECT_TRUE(reach_->Available());
  EXPECT_TRUE(reach_->HasCircuitReach());
  reach_->SetDeps({});
  EXPECT_FALSE(reach_->Available());
  EXPECT_FALSE(reach_->HasCircuitReach());
  EXPECT_FALSE(reach_->HasRelayHop(kPeer));
  EXPECT_EQ(reach_->PreferDialKey("account:peer", kPeer), kPeer);
  reach_->ForgetPath(kPeer); // no-ops without deps
  reach_->ReleasePeer(kPeer);
  reach_->AbortCircuitAttempts();
}

} // namespace
} // namespace pp::mesh
