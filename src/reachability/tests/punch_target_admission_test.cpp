// The punch target's admission (docs/PEER_REACH.md § 4.2b): the caps per introducer and in all, places given back by
// their slots, and a dropped introducer.

#include "mesh/reachability/PunchTargetAdmission.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

using Clock = std::chrono::steady_clock;
using Slots = std::vector<std::shared_ptr<PunchTargetAdmission::Slot>>;

const Clock::time_point kStart = Clock::time_point{} + std::chrono::hours(1);

std::string Introducer(const int i) {
  return "introducer-" + std::to_string(i);
}

TEST(PunchTargetAdmissionTest, AnIntroducerHasItsSessionsAtOnce) {
  PunchTargetAdmission admission;
  Slots held;
  for (size_t i = 0; i < kPunchTargetSessionsPerIntroducer; ++i) {
    held.push_back(admission.Admit(Introducer(1), kStart));
    ASSERT_NE(held.back(), nullptr) << i;
  }
  EXPECT_EQ(admission.Admit(Introducer(1), kStart), nullptr);
  EXPECT_NE(admission.Admit(Introducer(2), kStart), nullptr) << "another introducer's own";
  held.pop_back();
  EXPECT_EQ(admission.SessionsFrom(Introducer(1)), kPunchTargetSessionsPerIntroducer - 1);
  EXPECT_NE(admission.Admit(Introducer(1), kStart), nullptr) << "a place given back is taken again";
}

TEST(PunchTargetAdmissionTest, AllIntroducersHaveTheSessionsAtOnceTogether) {
  PunchTargetAdmission admission;
  Slots held;
  for (size_t i = 0; i < kPunchTargetSessions; ++i) {
    held.push_back(admission.Admit(Introducer(static_cast<int>(i / kPunchTargetSessionsPerIntroducer)), kStart));
    ASSERT_NE(held.back(), nullptr) << i;
  }
  EXPECT_EQ(admission.Sessions(), kPunchTargetSessions);
  EXPECT_EQ(admission.Admit(Introducer(99), kStart), nullptr) << "a new introducer, past the sessions in all";
  held.clear();
  EXPECT_EQ(admission.Sessions(), 0u);
  EXPECT_NE(admission.Admit(Introducer(99), kStart), nullptr);
}

TEST(PunchTargetAdmissionTest, AnIntroducerHasItsOffersAMinute) {
  PunchTargetAdmission admission;
  for (size_t i = 0; i < kPunchTargetOffersPerIntroducerPerMinute; ++i) {
    ASSERT_NE(admission.Admit(Introducer(1), kStart + std::chrono::milliseconds(i)), nullptr) << i;
  }
  EXPECT_EQ(admission.Admit(Introducer(1), kStart + std::chrono::seconds(59)), nullptr) << "every session ended";
  EXPECT_NE(admission.Admit(Introducer(2), kStart + std::chrono::seconds(59)), nullptr);
  EXPECT_NE(admission.Admit(Introducer(1), kStart + std::chrono::seconds(60)), nullptr) << "the next minute";
}

TEST(PunchTargetAdmissionTest, AllIntroducersHaveTheOffersAMinuteTogether) {
  PunchTargetAdmission admission;
  const size_t per = kPunchTargetOffersPerIntroducerPerMinute;
  for (size_t i = 0; i < kPunchTargetOffersPerMinute; ++i) {
    ASSERT_NE(admission.Admit(Introducer(static_cast<int>(i / per)), kStart), nullptr) << i;
  }
  EXPECT_EQ(admission.Admit(Introducer(99), kStart + std::chrono::seconds(59)), nullptr);
  EXPECT_NE(admission.Admit(Introducer(99), kStart + std::chrono::seconds(60)), nullptr);
}

TEST(PunchTargetAdmissionTest, ADeclinedOfferCountsNothing) {
  PunchTargetAdmission admission;
  Slots held;
  for (size_t i = 0; i < kPunchTargetSessionsPerIntroducer; ++i) {
    held.push_back(admission.Admit(Introducer(1), kStart));
  }
  const size_t declined = kPunchTargetOffersPerIntroducerPerMinute; // more than its minute's share, all declined
  for (size_t i = 0; i < declined; ++i) {
    ASSERT_EQ(admission.Admit(Introducer(1), kStart), nullptr);
  }
  held.clear();
  EXPECT_NE(admission.Admit(Introducer(1), kStart), nullptr) << "the declined ones took none of its minute";
}

TEST(PunchTargetAdmissionTest, ADroppedIntroducerGivesItsPlacesBackOnceAndStartsANewMinute) {
  PunchTargetAdmission admission;
  Slots held;
  for (size_t i = 0; i < kPunchTargetSessionsPerIntroducer; ++i) {
    held.push_back(admission.Admit(Introducer(1), kStart));
  }
  held.push_back(admission.Admit(Introducer(2), kStart));
  admission.DropIntroducer(Introducer(1));
  EXPECT_EQ(admission.SessionsFrom(Introducer(1)), 0u);
  EXPECT_EQ(admission.Sessions(), 1u) << "only the other introducer's";
  const auto after = admission.Admit(Introducer(1), kStart);
  ASSERT_NE(after, nullptr);
  held.erase(held.begin(), held.begin() + static_cast<std::ptrdiff_t>(kPunchTargetSessionsPerIntroducer));
  EXPECT_EQ(admission.SessionsFrom(Introducer(1)), 1u) << "the dropped slots gave back nothing of the new one's";
  EXPECT_EQ(admission.Sessions(), 2u);

  for (size_t i = 1; i < kPunchTargetOffersPerIntroducerPerMinute; ++i) {
    (void)admission.Admit(Introducer(3), kStart);
  }
  (void)admission.Admit(Introducer(3), kStart);
  ASSERT_EQ(admission.Admit(Introducer(3), kStart), nullptr) << "its minute is used up";
  admission.DropIntroducer(Introducer(3));
  EXPECT_NE(admission.Admit(Introducer(3), kStart), nullptr) << "its link went: a new minute";
}

TEST(PunchTargetAdmissionTest, ASlotOutlivingItsAdmissionGivesNothingBack) {
  std::shared_ptr<PunchTargetAdmission::Slot> slot;
  {
    PunchTargetAdmission admission;
    slot = admission.Admit(Introducer(1), kStart);
    ASSERT_NE(slot, nullptr);
  }
  slot.reset(); // no crash, nothing to give back to
}

} // namespace
} // namespace pp::mesh
