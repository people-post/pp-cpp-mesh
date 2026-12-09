#include "mesh/host/AmpLinkConfig.h"

#include <gtest/gtest.h>

using pp::mesh::AmpLinkTable;
using pp::mesh::MakeProductAmpLinkConfig;

// A device keeps Amp's small table; a host others connect to gets one link per client, or it
// refuses newcomers once a handful of devices and dead links fill it ("its link table is full").
TEST(AmpLinkConfigTest, AServerHasRoomForItsClients) {
  const pp::amp::PeerLinkConfig device = MakeProductAmpLinkConfig();
  const pp::amp::PeerLinkConfig server = MakeProductAmpLinkConfig(AmpLinkTable::Server);
  EXPECT_EQ(device.max_links, pp::amp::PeerLinkConfig{}.max_links);
  EXPECT_EQ(device.max_pending_inbound, pp::amp::PeerLinkConfig{}.max_pending_inbound);
  EXPECT_EQ(server.max_links, pp::mesh::kServerMaxLinks);
  EXPECT_EQ(server.max_pending_inbound, pp::mesh::kServerMaxPendingInbound);
  EXPECT_LT(server.max_pending_inbound, server.max_links) << "a handshake flood still cannot fill the table";
  EXPECT_EQ(server.keepalive_warm_interval, device.keepalive_warm_interval);
}

// The operator sizes a server's table (mesh.capacity.links); pending handshakes stay under half of it.
TEST(AmpLinkConfigTest, AServerTableTakesTheOperatorsSize) {
  const pp::amp::PeerLinkConfig big = MakeProductAmpLinkConfig(AmpLinkTable::Server, 20000);
  EXPECT_EQ(big.max_links, 20000u);
  EXPECT_EQ(big.max_pending_inbound, pp::mesh::kServerMaxPendingInbound);
  const pp::amp::PeerLinkConfig small = MakeProductAmpLinkConfig(AmpLinkTable::Server, 8);
  EXPECT_EQ(small.max_links, 8u);
  EXPECT_EQ(small.max_pending_inbound, 4u) << "a handshake flood still cannot fill the table";
  EXPECT_EQ(MakeProductAmpLinkConfig(AmpLinkTable::Device, 20000).max_links, pp::amp::PeerLinkConfig{}.max_links)
      << "a device keeps Amp's table";
}

// Amp's endpoint accepts a connection per link and per pending handshake: a big table is not capped at Amp's own
// default (the stress lab's 8000 parked clients stopped at 4096), and a device's endpoint is as before.
TEST(AmpLinkConfigTest, TheEndpointTakesWhatTheTableHolds) {
  const pp::amp::PeerLinkConfig big = MakeProductAmpLinkConfig(AmpLinkTable::Server, 20000);
  EXPECT_EQ(pp::mesh::AcceptedConnectionsFor(big), 20000u + big.max_pending_inbound);
  EXPECT_EQ(pp::mesh::AcceptedConnectionsFor(MakeProductAmpLinkConfig()), pp::mesh::kAmpDefaultAcceptedConnections);
}

// Each role turns Amp's budgets on (off by default in Amp v7.x); a serving node's are the most generous, for the many
// clients behind one CGNAT address and the relays opening a circuit each.
TEST(AmpLinkConfigTest, EachRoleTurnsTheBudgetsOn) {
  using pp::mesh::MeshRole;
  for (const MeshRole role : {MeshRole::Phone, MeshRole::Desktop, MeshRole::ServingNode}) {
    const pp::amp::PeerLinkConfig config = pp::mesh::MakeMeshLinkConfig(role);
    EXPECT_GT(config.budgets.pre_session.per_source, 0u) << pp::mesh::MeshRoleName(role);
    EXPECT_GT(config.budgets.pre_session.per_association, 0u) << pp::mesh::MeshRoleName(role);
    EXPECT_GT(config.budgets.opens.per_window, 0u) << pp::mesh::MeshRoleName(role);
    EXPECT_GT(config.budgets.min_rekey_interval.count(), 0) << pp::mesh::MeshRoleName(role);
    EXPECT_TRUE(pp::amp::ValidatePeerLinkConfig(config).isOk()) << pp::mesh::MeshRoleName(role);
  }
  const auto phone = pp::mesh::BudgetsFor(MeshRole::Phone);
  const auto desktop = pp::mesh::BudgetsFor(MeshRole::Desktop);
  const auto serving = pp::mesh::BudgetsFor(MeshRole::ServingNode);
  EXPECT_LT(phone.per_source, desktop.per_source);
  EXPECT_LT(desktop.per_source, serving.per_source);
  EXPECT_LT(desktop.opens, serving.opens);
  EXPECT_GT(serving.max_sources, desktop.max_sources);
  EXPECT_EQ(pp::mesh::MakeMeshLinkConfig(MeshRole::ServingNode).budgets.pre_session.per_source, 256u);
}

// The role picks the table: a serving node's is a server's, sized by the operator; a phone's and a desktop's Amp's.
TEST(AmpLinkConfigTest, TheRolePicksTheTable) {
  using pp::mesh::MeshRole;
  EXPECT_EQ(pp::mesh::MakeMeshLinkConfig(MeshRole::ServingNode, 20000).max_links, 20000u);
  EXPECT_EQ(pp::mesh::MakeMeshLinkConfig(MeshRole::ServingNode).max_links, pp::mesh::kServerMaxLinks);
  EXPECT_EQ(pp::mesh::MakeMeshLinkConfig(MeshRole::Phone, 20000).max_links, pp::amp::PeerLinkConfig{}.max_links);
  EXPECT_EQ(pp::mesh::MakeMeshLinkConfig(MeshRole::Desktop).keepalive_warm_interval,
            MakeProductAmpLinkConfig().keepalive_warm_interval);
}

// MeshTuning: each set field replaces the role's value, one unset keeps it, 0 turns a limit off; MakeMeshLinkConfig
// carries the result to Amp.
TEST(AmpLinkConfigTest, TheConfigurationOverridesTheRolesPresetFieldByField) {
  using pp::mesh::MeshRole;
  using pp::mesh::MeshTuning;
  const MeshTuning tuning{.per_source = 1000, .opens = 0};
  const auto budgets = pp::mesh::EffectiveBudgets(MeshRole::ServingNode, tuning);
  EXPECT_EQ(budgets.per_source, 1000u);
  EXPECT_EQ(budgets.opens, 0u);
  EXPECT_EQ(budgets.max_sources, pp::mesh::BudgetsFor(MeshRole::ServingNode).max_sources);
  const pp::amp::PeerLinkConfig config = pp::mesh::MakeMeshLinkConfig(MeshRole::ServingNode, 0, tuning);
  EXPECT_EQ(config.budgets.pre_session.per_source, 1000u);
  EXPECT_EQ(config.budgets.opens.per_window, 0u) << "0 turns the open budget off";
  EXPECT_TRUE(pp::amp::ValidatePeerLinkConfig(config).isOk());
  EXPECT_EQ(pp::mesh::MakeMeshLinkConfig(MeshRole::Phone).budgets.opens.per_window,
            pp::mesh::BudgetsFor(MeshRole::Phone).opens)
      << "no tuning: the preset";
}
