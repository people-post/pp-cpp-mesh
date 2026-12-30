// GCC 13 (Ubuntu 24.04's) reads the error string of a MeshHost::DirectoryNodesRoe, moved into an optional by these
// tests' list callbacks, as maybe-uninitialized inside libstdc++: a false positive (as in mesh_host_methods_test.cpp).
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif

#include "mesh/host/MeshClientSetup.h"

#include "common/ValueJson.h"
#include "crypto/MlDsa.h"
#include "crypto/PeerId.h"
#include "mesh/host/MeshHost.h"
#include "mesh/testing/host_testing.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// A client's setup (README, "The host methods"): the DHT and the directory as a host that takes no part configures
// them, through MeshHost's public methods.

namespace pp::mesh {
namespace {

/** A and B on one in-memory network, driven by hand; A dials, B takes inbound. */
struct TwoHosts {
  std::unique_ptr<test::AmpMeshHarness> h;
  MetricsRegistry metrics;
  MeshHost a{MeshExecutors{}, metrics};
  MeshHost b{MeshExecutors{}, metrics};

  bool Attach() {
    auto harness = test::AmpMeshHarness::Create();
    if (!harness) {
      return false;
    }
    h = std::move(*harness);
    return test::AttachAmpStack(a, std::move(h->stack_a), h->ma_a) &&
           test::AttachAmpStack(b, std::move(h->stack_b), h->ma_b);
  }

  void RunUntil(const std::function<bool()>& done, const int rounds = 2000) {
    for (int i = 0; i < rounds && !done(); ++i) {
      a.Tick();
      b.Tick();
      h->clock->Advance(10);
    }
  }

  ~TwoHosts() {
    a.Stop();
    b.Stop();
  }
};

/** A PeerId nobody holds a record of: each lookup its own target, so no lookup answers from an earlier one. */
std::string FreshPeerId() {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  if (!keys) {
    return {};
  }
  return crypto::PeerIdFromMlDsaPublicKey(keys->public_key).valueOr(std::string{});
}

std::optional<common::Object> DhtStatus(const MeshHost& host) {
  return common::TryParseObject(host.DhtOpsStatusJson());
}

/** The status's `reach.wired`; none when the status has no such field. */
std::optional<bool> ReachWired(const MeshHost& host) {
  const auto status = DhtStatus(host);
  const common::Object* reach = status ? status->getObject("reach") : nullptr;
  return reach ? common::ObjectBool(*reach, "wired") : std::nullopt;
}

/** B serves the DHT (it answers lookups) and takes no part: a lookup it is asked answers NotFound. */
void ServeDht(TwoHosts& t) {
  AmpDhtProtocolConfig served;
  served.local_peer_id = t.h->peer_id_b;
  served.query_peer_keys = std::vector<std::string>{};
  t.b.ConfigureAmpDht(std::move(served));
  t.b.RefreshAmpDhtHosting(true);
}

/** A's lookup of `target`: what it answered, none when it did not within the rounds. */
std::optional<MeshHost::PeerRecordRoe> LookUp(TwoHosts& t, const std::string& target) {
  auto found = std::make_shared<std::optional<MeshHost::PeerRecordRoe>>();
  t.a.FindPeerRecord(target, [found](MeshHost::PeerRecordRoe r) { *found = std::move(r); });
  t.RunUntil([&found] { return found->has_value(); });
  return *found;
}

/** The lookup asked someone (B answered it had no record), not nobody. */
bool Asked(const std::optional<MeshHost::PeerRecordRoe>& r) {
  return r && !*r && r->error().GetCode() == AmpDhtProtocol::Err::NotFound;
}

/** The lookup had nobody to ask. */
bool AskedNobody(const std::optional<MeshHost::PeerRecordRoe>& r) {
  return r && !*r && r->error().GetCode() == AmpDhtProtocol::Err::InvalidRequest &&
         r->error().message == "no dht query peers configured";
}

// A client takes no part: it does not publish or help, looks up through its query peers, and serves no DHT, even on a
// host that served one.
TEST(MeshClientSetupTest, ADhtClientTakesNoPartAndServesNone) {
  TwoHosts t;
  ConfigureDhtClient(t.a, {}); // Amp down: nothing
  EXPECT_EQ(t.a.DhtOpsStatusJson(), "{}");
  ASSERT_TRUE(t.Attach());
  ServeDht(t);
  ASSERT_TRUE(t.b.Serving().dht);

  ConfigureDhtClient(t.b, {});
  EXPECT_FALSE(t.b.Serving().dht) << "a client serves no DHT";
  const auto status = DhtStatus(t.b);
  ASSERT_TRUE(status.has_value());
  EXPECT_EQ(common::ObjectBool(*status, "participate"), std::optional<bool>(false));
  EXPECT_EQ(common::ObjectString(*status, "lookup"), std::optional<std::string>("query_peers"));
  EXPECT_EQ(status->getObject("help"), nullptr) << "it helps nobody";
}

// The query peers (as MeshHost::ConfigureAmpDht's): unset is the mesh's own, kept current as they change; set is
// exactly that list, and an empty one asks nobody.
TEST(MeshClientSetupTest, ADhtClientAsksTheMeshsOwnQueryPeersOrExactlyItsList) {
  TwoHosts t;
  ASSERT_TRUE(t.Attach());
  ServeDht(t);
  ASSERT_TRUE(t.a.RegisterEndpoint(t.h->peer_id_b, t.h->ma_b).isOk());

  ConfigureDhtClient(t.a, {.query_peer_keys = {}}); // a braced {} is unset
  EXPECT_TRUE(AskedNobody(LookUp(t, FreshPeerId()))) << "the mesh has no query peers yet";
  const MeshRegistration b_first = t.a.AddQueryPeers({t.h->peer_id_b}, MeshQueryPeerRank::BeforeDerived);
  EXPECT_TRUE(Asked(LookUp(t, FreshPeerId()))) << "the mesh's own, kept current: B now";

  ConfigureDhtClient(t.a, {.query_peer_keys = std::vector<std::string>{}});
  EXPECT_TRUE(AskedNobody(LookUp(t, FreshPeerId()))) << "an empty list asks nobody, whatever the mesh's own";

  ConfigureDhtClient(t.a, {.query_peer_keys = std::vector<std::string>{t.h->peer_id_b}});
  EXPECT_TRUE(Asked(LookUp(t, FreshPeerId()))) << "exactly the list given";
}

// The DHT's limits are the caller's: at most `max_concurrent_lookups` lookups in flight (the default, 4, would let the
// second go).
TEST(MeshClientSetupTest, ADhtClientRunsOnTheLimitsItIsGiven) {
  TwoHosts t;
  ASSERT_TRUE(t.Attach());
  ServeDht(t);
  ASSERT_TRUE(t.a.RegisterEndpoint(t.h->peer_id_b, t.h->ma_b).isOk());
  DhtClientSetup setup;
  setup.query_peer_keys = std::vector<std::string>{t.h->peer_id_b};
  setup.tunables.max_concurrent_lookups = 1;
  ConfigureDhtClient(t.a, std::move(setup));

  auto first = std::make_shared<std::optional<MeshHost::PeerRecordRoe>>();
  auto second = std::make_shared<std::optional<MeshHost::PeerRecordRoe>>();
  t.a.FindPeerRecord(FreshPeerId(), [first](MeshHost::PeerRecordRoe r) { *first = std::move(r); });
  t.a.FindPeerRecord(FreshPeerId(), [second](MeshHost::PeerRecordRoe r) { *second = std::move(r); });
  t.RunUntil([&first, &second] { return first->has_value() && second->has_value(); });
  EXPECT_TRUE(Asked(*first));
  ASSERT_TRUE(second->has_value());
  ASSERT_FALSE(**second);
  EXPECT_EQ((*second)->error().GetCode(), AmpDhtProtocol::Err::ConcurrencyLimit) << "one in flight at most";
}

// The reach record reaches the DHT: the status says it is wired.
TEST(MeshClientSetupTest, ADhtClientsReachRecordIsWired) {
  TwoHosts t;
  ASSERT_TRUE(t.Attach());
  ConfigureDhtClient(t.a, {});
  EXPECT_EQ(ReachWired(t.a), std::optional<bool>(false)) << "none given";
  ConfigureDhtClient(t.a, {.reach_held_down = [](const std::string&) { return false; }});
  EXPECT_EQ(ReachWired(t.a), std::optional<bool>(true));
}

/** The status's `helped` object, while the lookup in force is `Helped`. */
std::optional<common::Object> HelpedStatus(const MeshHost& host) {
  const auto status = DhtStatus(host);
  const common::Object* helped = status ? status->getObject("helped") : nullptr;
  return helped ? std::optional<common::Object>(*helped) : std::nullopt;
}

// The asker's side, none set: the configuration as before it was in the setup, looking up through the query peers.
TEST(MeshClientSetupTest, ADhtClientWithNoLookupSetAsksItsQueryPeers) {
  TwoHosts t;
  ASSERT_TRUE(t.Attach());
  ConfigureDhtClient(t.a, {});
  const auto status = DhtStatus(t.a);
  ASSERT_TRUE(status.has_value());
  EXPECT_EQ(common::ObjectString(*status, "lookup"), std::optional<std::string>("query_peers"));
  EXPECT_EQ(status->getObject("helped"), nullptr) << "no helpers";
}

// `lookup` and `helpers` reach the DHT: a helped lookup asks the helper given.
TEST(MeshClientSetupTest, ADhtClientsHelpedLookupAsksItsHelpers) {
  TwoHosts t;
  ASSERT_TRUE(t.Attach());
  ServeDht(t);
  ASSERT_TRUE(t.a.RegisterEndpoint(t.h->peer_id_b, t.h->ma_b).isOk());
  DhtClientSetup setup;
  setup.lookup = DhtLookupMode::Helped;
  setup.helpers = {t.h->peer_id_b};
  ConfigureDhtClient(t.a, std::move(setup));
  EXPECT_EQ(common::ObjectString(DhtStatus(t.a).value_or(common::Object{}), "lookup"),
            std::optional<std::string>("helped"));

  const auto found = LookUp(t, FreshPeerId());
  ASSERT_TRUE(found.has_value());
  EXPECT_FALSE(!*found && found->error().GetCode() == AmpDhtProtocol::Err::NoHelpers) << "it had a helper to ask";
  const auto helped = HelpedStatus(t.a);
  ASSERT_TRUE(helped.has_value());
  EXPECT_GE(common::ObjectInt64(*helped, "asks").value_or(0), 1) << "an ask left for B";
}

// A helped lookup with no helpers, as the DHT's own rule says: NoHelpers at once (not the query peers).
TEST(MeshClientSetupTest, ADhtClientsHelpedLookupWithNoHelpersHasNobodyToAsk) {
  TwoHosts t;
  ASSERT_TRUE(t.Attach());
  ServeDht(t);
  ASSERT_TRUE(t.a.RegisterEndpoint(t.h->peer_id_b, t.h->ma_b).isOk());
  DhtClientSetup setup;
  setup.query_peer_keys = std::vector<std::string>{t.h->peer_id_b};
  setup.lookup = DhtLookupMode::Helped;
  ConfigureDhtClient(t.a, std::move(setup));
  const auto found = LookUp(t, FreshPeerId());
  ASSERT_TRUE(found.has_value());
  ASSERT_FALSE(*found);
  EXPECT_EQ(found->error().GetCode(), AmpDhtProtocol::Err::NoHelpers);
}

// `helper_order` and `helper_order_secret` reach the DHT: `ByTarget` holds with a long enough secret, and one shorter
// than kHelperOrderSecretLeastBytes leaves `InTurn` in force, as the DHT's own rule says.
TEST(MeshClientSetupTest, ADhtClientsHelperOrderFollowsItsSecret) {
  TwoHosts t;
  ASSERT_TRUE(t.Attach());
  const auto order_with = [&t](const size_t secret_bytes) -> std::optional<std::string> {
    DhtClientSetup setup;
    setup.lookup = DhtLookupMode::Helped;
    setup.helpers = {t.h->peer_id_b};
    setup.helper_order = DhtHelperOrder::ByTarget;
    setup.helper_order_secret = std::vector<uint8_t>(secret_bytes, 7);
    ConfigureDhtClient(t.a, std::move(setup));
    const auto helped = HelpedStatus(t.a);
    return helped ? common::ObjectString(*helped, "helper_order") : std::nullopt;
  };
  EXPECT_EQ(order_with(kHelperOrderSecretLeastBytes), std::optional<std::string>("by_target"));
  EXPECT_EQ(order_with(kHelperOrderSecretLeastBytes - 1), std::optional<std::string>("in_turn")) << "too short";
}

// A client's directory: unset query peers are the mesh's own, kept current; set is exactly that list, an empty one
// asking nobody; `choose_query_peers` picks whom a list asks; and it serves no directory, even on a host that served
// one.
TEST(MeshClientSetupTest, ADirectoryClientAsksItsQueryPeersAndServesNone) {
  TwoHosts t;
  ASSERT_TRUE(t.Attach());
  AmpDirectoryProtocolConfig served;
  served.local_peer_id = t.h->peer_id_b;
  t.b.ConfigureAmpDirectory(served);
  t.b.RefreshAmpDirectoryHosting(true);
  MeshOwnRow own;
  own.account_id = "account:node-b";
  t.b.SetOwnDirectoryRow(own, /*serve_known_rows=*/false);
  ASSERT_TRUE(t.a.RegisterEndpoint(t.h->peer_id_b, t.h->ma_b).isOk());

  using Listed = std::optional<MeshHost::DirectoryNodesRoe>;
  const auto list = [&t]() -> Listed {
    auto listed = std::make_shared<Listed>();
    t.a.ListDirectoryNodes([listed](MeshHost::DirectoryNodesRoe r) { *listed = std::move(r); });
    t.RunUntil([&listed] { return listed->has_value(); });
    return *listed;
  };
  const auto lists_b = [](const Listed& listed) {
    return listed && *listed && (*listed)->size() == 1 && (*listed)->front().account_id == "account:node-b";
  };
  const auto refused = [](const Listed& listed, const std::string& message) {
    return listed && !*listed && listed->error().message == message;
  };

  t.a.RefreshAmpDirectoryHosting(true);
  ASSERT_TRUE(t.a.Serving().directory);
  ConfigureDirectoryClient(t.a, {});
  EXPECT_FALSE(t.a.Serving().directory) << "a client serves no directory";
  EXPECT_TRUE(refused(list(), "no directory query peers configured")) << "the mesh has none yet";
  const MeshRegistration b_first = t.a.AddQueryPeers({t.h->peer_id_b}, MeshQueryPeerRank::BeforeDerived);
  EXPECT_TRUE(lists_b(list())) << "the mesh's own, kept current: B now";

  ConfigureDirectoryClient(t.a, {.query_peer_keys = std::vector<std::string>{}});
  EXPECT_TRUE(refused(list(), "no directory query peers configured")) << "an empty list asks nobody";

  std::vector<std::vector<std::string>> offered;
  ConfigureDirectoryClient(t.a, {.query_peer_keys = std::vector<std::string>{t.h->peer_id_b},
                                 .choose_query_peers = [&offered](const std::vector<std::string>& keys) {
                                   offered.push_back(keys);
                                   return keys;
                                 }});
  EXPECT_TRUE(lists_b(list())) << "exactly the list given";
  EXPECT_EQ(offered, (std::vector<std::vector<std::string>>{{t.h->peer_id_b}})) << "the list chose from it";

  ConfigureDirectoryClient(
      t.a, {.choose_query_peers = [](const std::vector<std::string>&) { return std::vector<std::string>{}; }});
  EXPECT_TRUE(refused(list(), "no directory query peer worth asking now")) << "none chosen: nobody asked";
}

} // namespace
} // namespace pp::mesh
