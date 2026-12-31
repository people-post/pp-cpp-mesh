#include "mesh/host/AmpLinkConfig.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <limits>

namespace {

using pp::mesh::EffectiveLimits;
using pp::mesh::MakeMeshLinkConfig;
using pp::mesh::MeshLimits;
using pp::mesh::MeshRole;
using pp::mesh::PresetFor;

// A device keeps Amp's small table; a host others connect to (a ServingNode) gets one link per client, or it refuses
// newcomers once a handful of devices and dead links fill it ("its link table is full").
TEST(AmpLinkConfigTest, AServerHasRoomForItsClients) {
  const pp::amp::PeerLinkConfig device = MakeMeshLinkConfig(MeshRole::Desktop);
  const pp::amp::PeerLinkConfig server = MakeMeshLinkConfig(MeshRole::ServingNode);
  EXPECT_EQ(device.max_links, pp::amp::PeerLinkConfig{}.max_links);
  EXPECT_EQ(device.max_pending_inbound, pp::amp::PeerLinkConfig{}.max_pending_inbound);
  EXPECT_EQ(server.max_links, pp::mesh::kServerMaxLinks);
  EXPECT_EQ(server.max_pending_inbound, pp::mesh::kServerMaxPendingInbound);
  EXPECT_LT(server.max_pending_inbound, server.max_links) << "a handshake flood still cannot fill the table";
  EXPECT_EQ(server.keepalive_warm_interval, device.keepalive_warm_interval);
  EXPECT_EQ(device.keepalive_warm_interval, pp::mesh::kProductWarmKeepaliveInterval);
}

// The operator sizes the table (limits.max_links, v12; was capacity.links); pending handshakes stay under half of it.
TEST(AmpLinkConfigTest, ATableSizedAloneKeepsItsPendingUnderHalf) {
  const MeshLimits big = EffectiveLimits(MeshRole::ServingNode, MeshLimits{.max_links = 20000});
  EXPECT_EQ(big.max_links, 20000u);
  EXPECT_EQ(big.max_pending_inbound, pp::mesh::kServerMaxPendingInbound);
  const MeshLimits small = EffectiveLimits(MeshRole::ServingNode, MeshLimits{.max_links = 8});
  EXPECT_EQ(small.max_links, 8u);
  EXPECT_EQ(small.max_pending_inbound, 4u) << "a handshake flood still cannot fill the table";
  const MeshLimits both = EffectiveLimits(MeshRole::ServingNode, MeshLimits{.max_links = 8, .max_pending_inbound = 6});
  EXPECT_EQ(both.max_pending_inbound, 6u) << "said: as said";
  EXPECT_EQ(MakeMeshLinkConfig(EffectiveLimits(MeshRole::Phone, MeshLimits{.max_links = 20000})).max_links, 20000u)
      << "the operator's word, any role";
}

// Each role's preset sets every limit, and turns Amp's budgets on; a serving node's are the most generous, for the many
// clients behind one CGNAT address and the relays opening a circuit each.
TEST(AmpLinkConfigTest, EachRolesPresetSetsEveryLimitAndTurnsTheBudgetsOn) {
  for (const MeshRole role : {MeshRole::Phone, MeshRole::Desktop, MeshRole::ServingNode}) {
    const MeshLimits preset = PresetFor(role);
    EXPECT_TRUE(preset.max_links && preset.max_pending_inbound && preset.per_source && preset.max_sources &&
                preset.per_association && preset.opens && preset.min_rekey_interval && preset.unanswered_send_window &&
                preset.turn_budget)
        << pp::mesh::MeshRoleName(role);
    const pp::amp::PeerLinkConfig config = MakeMeshLinkConfig(role);
    EXPECT_GT(config.budgets.pre_session.per_source, 0u) << pp::mesh::MeshRoleName(role);
    EXPECT_GT(config.budgets.pre_session.per_association, 0u) << pp::mesh::MeshRoleName(role);
    EXPECT_GT(config.budgets.opens.per_window, 0u) << pp::mesh::MeshRoleName(role);
    EXPECT_GT(config.budgets.min_rekey_interval.count(), 0) << pp::mesh::MeshRoleName(role);
    EXPECT_EQ(config.unanswered_send_window, std::chrono::milliseconds(15000))
        << pp::mesh::MeshRoleName(role) << ": the same for every role (both ends as patient)";
    EXPECT_TRUE(pp::amp::ValidatePeerLinkConfig(config).isOk()) << pp::mesh::MeshRoleName(role);
  }
  const MeshLimits phone = PresetFor(MeshRole::Phone);
  const MeshLimits desktop = PresetFor(MeshRole::Desktop);
  const MeshLimits serving = PresetFor(MeshRole::ServingNode);
  EXPECT_LT(*phone.per_source, *desktop.per_source);
  EXPECT_LT(*desktop.per_source, *serving.per_source);
  EXPECT_LT(*desktop.opens, *serving.opens);
  EXPECT_GT(*serving.max_sources, *desktop.max_sources);
  EXPECT_EQ(MakeMeshLinkConfig(MeshRole::ServingNode).budgets.pre_session.per_source, 256u);
  EXPECT_EQ(MakeMeshLinkConfig(MeshRole::Phone).max_links, pp::amp::PeerLinkConfig{}.max_links);
}

// A serving node's table, and any size an operator gives it, keep a valid config: Amp's dial book follows max_links,
// and the mesh leaves the book's room as Amp has it.
TEST(AmpLinkConfigTest, AnyTableSizeKeepsAValidConfig) {
  const pp::amp::PeerLinkConfig serving = MakeMeshLinkConfig(MeshRole::ServingNode);
  EXPECT_EQ(serving.max_links, pp::mesh::kServerMaxLinks);
  EXPECT_TRUE(pp::amp::ValidatePeerLinkConfig(serving).isOk());
  for (const size_t links :
       {size_t{1}, size_t{1012}, pp::mesh::kServerMaxLinks, size_t{100000}, std::numeric_limits<size_t>::max()}) {
    for (const MeshRole role : {MeshRole::Phone, MeshRole::Desktop, MeshRole::ServingNode}) {
      const pp::amp::PeerLinkConfig config = MakeMeshLinkConfig(EffectiveLimits(role, MeshLimits{.max_links = links}));
      EXPECT_EQ(config.max_links, links);
      EXPECT_EQ(config.dial_book_room, pp::amp::PeerLinkConfig{}.dial_book_room) << links;
      EXPECT_TRUE(pp::amp::ValidatePeerLinkConfig(config).isOk()) << pp::mesh::MeshRoleName(role) << " " << links;
    }
  }
}

// The configuration overrides the role's preset field by field: one set replaces it, one unset keeps it, 0 turns an
// Amp budget off; MakeMeshLinkConfig carries the result to Amp.
TEST(AmpLinkConfigTest, TheConfigurationOverridesTheRolesPresetFieldByField) {
  const MeshLimits limits = EffectiveLimits(MeshRole::ServingNode, MeshLimits{.per_source = 1000, .opens = 0});
  EXPECT_EQ(limits.per_source, 1000u);
  EXPECT_EQ(limits.opens, 0u);
  EXPECT_EQ(limits.max_sources, PresetFor(MeshRole::ServingNode).max_sources);
  EXPECT_EQ(limits.turn_budget, PresetFor(MeshRole::ServingNode).turn_budget);
  const pp::amp::PeerLinkConfig config = MakeMeshLinkConfig(limits);
  EXPECT_EQ(config.budgets.pre_session.per_source, 1000u);
  EXPECT_EQ(config.budgets.opens.per_window, 0u) << "0 turns the open budget off";
  EXPECT_TRUE(pp::amp::ValidatePeerLinkConfig(config).isOk());
  EXPECT_EQ(MakeMeshLinkConfig(MeshRole::Phone).budgets.opens.per_window, *PresetFor(MeshRole::Phone).opens)
      << "no overrides: the preset";
}

// A host's limits tune the unanswered-send window (an operator's or an app's config); 0 turns the probe off.
TEST(AmpLinkConfigTest, AnOverrideTunesTheUnansweredSendWindow) {
  MeshLimits overrides;
  overrides.unanswered_send_window = std::chrono::milliseconds(5000);
  EXPECT_EQ(MakeMeshLinkConfig(EffectiveLimits(MeshRole::ServingNode, overrides)).unanswered_send_window,
            std::chrono::milliseconds(5000));
  overrides.unanswered_send_window = std::chrono::milliseconds(0);
  EXPECT_EQ(MakeMeshLinkConfig(EffectiveLimits(MeshRole::Phone, overrides)).unanswered_send_window.count(), 0);
}

} // namespace
