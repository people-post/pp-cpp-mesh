#include "mesh/l4/shared/RelayAdmission.h"

#include <gtest/gtest.h>

// Whom a relay serves beyond its contacts (MB005, v13.11): a rule evaluated against the node's reachability at each
// admission; without one, as before (the Public bit; an empty contact list admits all).

namespace pp::mesh {
namespace {

const std::unordered_set<std::string> kContacts = {"friend"};
const RelayScopeMask kNoPublic = kRelayScopeLinkSiteSocial;

TEST(RelayAdmissionTest, AContactIsAlwaysServed) {
  for (const auto rule : {RelayStrangers::Always, RelayStrangers::UnlessUnreachable, RelayStrangers::Never}) {
    EXPECT_TRUE(RelayAdmitsDialer(kNoPublic, rule, /*unreachable=*/true, "friend", kContacts));
  }
}

TEST(RelayAdmissionTest, AStrangerIsServedAsTheRuleSays) {
  EXPECT_TRUE(RelayAdmitsDialer(kNoPublic, RelayStrangers::Always, true, "stranger", kContacts));
  EXPECT_TRUE(RelayAdmitsDialer(kNoPublic, RelayStrangers::UnlessUnreachable, false, "stranger", kContacts))
      << "reachable (or Unknown / Checking): served";
  EXPECT_FALSE(RelayAdmitsDialer(kNoPublic, RelayStrangers::UnlessUnreachable, true, "stranger", kContacts))
      << "OutboundOnly or Blocked: refused";
  EXPECT_FALSE(RelayAdmitsDialer(kNoPublic, RelayStrangers::Never, false, "stranger", kContacts));
  EXPECT_FALSE(RelayAdmitsDialer(kNoPublic, RelayStrangers::Never, false, "stranger", {}))
      << "Never is strict: an empty contact list admits no stranger";
  EXPECT_FALSE(RelayAdmitsDialer(kNoPublic, RelayStrangers::Always, false, "", kContacts)) << "no PeerId: never";
}

TEST(RelayAdmissionTest, WithoutARuleTheOldBehaviourStays) {
  const RelayScopeMask with_public = kNoPublic | static_cast<RelayScopeMask>(RelayScope::Public);
  EXPECT_TRUE(RelayAdmitsDialer(kNoPublic, std::nullopt, true, "stranger", {})) << "an empty list admits all";
  EXPECT_FALSE(RelayAdmitsDialer(kNoPublic, std::nullopt, false, "stranger", kContacts));
  EXPECT_TRUE(RelayAdmitsDialer(with_public, std::nullopt, true, "stranger", kContacts)) << "the Public bit";
}

} // namespace
} // namespace pp::mesh
