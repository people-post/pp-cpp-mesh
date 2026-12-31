#include "mesh/shared/JobBookings.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <string>

namespace pp::mesh {
namespace {

// The put-back rule every job path keeps (docs/PEER_REACH.md § 4.2b), on one runtime's dial book: B's PeerId is the
// key, at addresses on documentation networks (nothing is dialled).
class JobBookingsTest : public ::testing::Test {
protected:
  void SetUp() override {
    auto made = test::AmpMeshHarness::Create();
    ASSERT_TRUE(made) << made.error().message;
    h_ = std::move(*made);
    peer_ = h_->peer_id_b;
    const size_t port = h_->ma_b.find("/udp/") + 5;
    tail_ = h_->ma_b.substr(h_->ma_b.find('/', port));
    bookings_ = std::make_shared<JobBookings>(Runtime());
  }

  pp::amp::AmpRuntime& Runtime() { return *h_->runtime_a; }
  std::string At(const int host) const { return "/ip4/198.51.100." + std::to_string(host) + "/udp/4001" + tail_; }
  std::optional<std::string> First() { return Runtime().PreferredMultiaddr(peer_); }
  /** A job's end, off the lane as the test is: posted there, and run. */
  void End(const std::string& key, const bool keep = false) {
    bookings_->End(key, keep);
    h_->PumpBoth();
  }

  std::unique_ptr<test::AmpMeshHarness> h_;
  std::string peer_;
  std::string tail_;
  std::shared_ptr<JobBookings> bookings_;
};

TEST_F(JobBookingsTest, AJobOnAKeyNobodyHadLeavesNoKey) {
  bookings_->Book(peer_, {At(1), At(2)});
  EXPECT_EQ(First(), At(2));
  End(peer_);
  EXPECT_EQ(First(), std::nullopt);
}

TEST_F(JobBookingsTest, AJobOnAKnownKeyPutsBackTheAddressFirstBefore) {
  ASSERT_TRUE(Runtime().RegisterEndpoint(peer_, At(9)));
  bookings_->Book(peer_, {At(1)});
  EXPECT_EQ(First(), At(1));
  End(peer_);
  EXPECT_EQ(First(), At(9));
}

TEST_F(JobBookingsTest, TwoJobsOnOneKeyPutItBackWhenTheLastEnds) {
  bookings_->Book(peer_, {At(1)});
  bookings_->Book(peer_, {At(2)});
  EXPECT_EQ(bookings_->JobsOn(peer_), 2U);
  End(peer_);
  EXPECT_EQ(First(), At(2)); // the other job still dials there
  End(peer_);
  EXPECT_EQ(bookings_->JobsOn(peer_), 0U);
  EXPECT_EQ(First(), std::nullopt); // as the first job found it: neither job's address
}

TEST_F(JobBookingsTest, AnAddressRegisteredMeanwhileStays) {
  bookings_->Book(peer_, {At(1)});
  ASSERT_TRUE(Runtime().RegisterEndpoint(peer_, At(5)));
  End(peer_);
  EXPECT_EQ(First(), At(5));
}

TEST_F(JobBookingsTest, AJobThatKeepsLeavesWhatTheJobsRegistered) {
  bookings_->Book(peer_, {At(1)});
  bookings_->Book(peer_, {At(2)});
  End(peer_, /*keep=*/true);
  End(peer_);
  EXPECT_EQ(First(), At(2));
}

TEST_F(JobBookingsTest, APutBackListTakesThePlaceOfTheAddressFirstBefore) {
  ASSERT_TRUE(Runtime().RegisterEndpoint(peer_, At(9)));
  bookings_->Book(peer_, {At(1)}, std::vector<std::string>{At(7), At(8)});
  End(peer_);
  EXPECT_EQ(First(), At(7));
}

TEST_F(JobBookingsTest, APutBackListIsAllTheKeyIsDialledAt) {
  ASSERT_TRUE(Runtime().RegisterEndpoints(peer_, {At(1), At(9)}));  // proved: the host's own word
  bookings_->Book(peer_, {At(1)}, std::vector<std::string>{At(7)}); // At(1) alone, its proof kept
  std::optional<std::vector<std::string>> proved_tried;             // the dial's, once it failed
  const auto listening = Runtime().AddLinkEventListener([&](const pp::amp::LinkEvent& event) {
    if (event.dial_key == peer_ && event.kind == pp::amp::LinkEvent::Kind::DialFailed) {
      proved_tried = event.proved_addresses_tried;
    }
  });
  Runtime().PostToIo([this] { // on the lane: the end is put back at once, then the key dialled
    bookings_->End(peer_);
    Runtime().EnsureAssociation(peer_, [](auto) {});
  });
  for (int i = 0; i < 2000 && !proved_tried; ++i) {
    h_->clock->Advance(50);
    h_->PumpBoth();
  }
  Runtime().RemoveLinkEventListener(listening);
  ASSERT_TRUE(proved_tried);
  EXPECT_TRUE(proved_tried->empty()) << "an address the list replaced was tried: " << proved_tried->front();
}

// A registration posted to the lane during a job (as a port's off the lane is) lands before the job's end, which
// leaves the key to it, or after, booking the key again: it stays in either order.
TEST_F(JobBookingsTest, ARegistrationPostedDuringTheJobStaysWhicheverLandsFirst) {
  for (const bool lands_first : {true, false}) {
    Runtime().UnregisterEndpoint(peer_);
    bookings_->Book(peer_, {At(1)});
    const auto post_registration = [this] {
      Runtime().PostToIo([this] { (void)Runtime().RegisterEndpoint(peer_, At(5), pp::amp::AddressProof::Unproven); });
    };
    if (lands_first) {
      post_registration();
      bookings_->End(peer_); // posted after it
    } else {
      bookings_->End(peer_);
      EXPECT_EQ(bookings_->JobsOn(peer_), 1U) << "off the lane, the end waits for the lane's turn";
      post_registration();
    }
    h_->PumpBoth();
    EXPECT_EQ(bookings_->JobsOn(peer_), 0U) << lands_first;
    EXPECT_EQ(First(), At(5)) << (lands_first ? "landed first: left to it" : "landed after: booked again");
  }
}

TEST_F(JobBookingsTest, AnEndWithNoJobChangesNothing) {
  ASSERT_TRUE(Runtime().RegisterEndpoint(peer_, At(9)));
  End(peer_);
  EXPECT_EQ(First(), At(9));
}

TEST_F(JobBookingsTest, OneRuntimeHasOneWhileItIsHeld) {
  const std::shared_ptr<JobBookings> one = JobBookings::Of(Runtime());
  EXPECT_EQ(JobBookings::Of(Runtime()), one);
  EXPECT_NE(JobBookings::Of(*h_->runtime_b), one);
  one->Book(peer_, {At(1)});
  EXPECT_EQ(JobBookings::Of(Runtime())->JobsOn(peer_), 1U);
  one->End(peer_);
}

} // namespace
} // namespace pp::mesh
