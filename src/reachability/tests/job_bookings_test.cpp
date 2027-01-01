#include "mesh/shared/JobBookings.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>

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
  using Booked = std::shared_ptr<JobBookings::Booking>;
  /** A job's end, off the lane as the test is: posted there, and run. */
  void End(const Booked& booked, const bool keep = false) {
    booked->End(keep);
    h_->PumpBoth();
  }

  /** The proved addresses a dial of the key tried before it failed (the book past its first address). */
  std::optional<std::vector<std::string>> ProvedTriedOnADial() {
    std::optional<std::vector<std::string>> proved_tried;
    const auto listening = Runtime().AddLinkEventListener([&](const pp::amp::LinkEvent& event) {
      if (event.dial_key == peer_ && event.kind == pp::amp::LinkEvent::Kind::DialFailed) {
        proved_tried = event.proved_addresses_tried;
      }
    });
    Runtime().PostToIo([this] { Runtime().EnsureAssociation(peer_, [](auto) {}); });
    for (int i = 0; i < 2000 && !proved_tried; ++i) {
      h_->clock->Advance(50);
      h_->PumpBoth();
    }
    Runtime().RemoveLinkEventListener(listening);
    return proved_tried;
  }

  std::unique_ptr<test::AmpMeshHarness> h_;
  std::string peer_;
  std::string tail_;
  std::shared_ptr<JobBookings> bookings_;
};

TEST_F(JobBookingsTest, AJobOnAKeyNobodyHadLeavesNoKey) {
  const Booked booked = bookings_->Book(peer_, {At(1), At(2)});
  EXPECT_EQ(First(), At(2));
  End(booked);
  EXPECT_EQ(First(), std::nullopt);
}

TEST_F(JobBookingsTest, AJobOnAKnownKeyPutsBackTheAddressFirstBefore) {
  ASSERT_TRUE(Runtime().RegisterEndpoint(peer_, At(9)));
  const Booked booked = bookings_->Book(peer_, {At(1)});
  EXPECT_EQ(First(), At(1));
  End(booked);
  EXPECT_EQ(First(), At(9));
}

TEST_F(JobBookingsTest, TwoJobsOnOneKeyPutItBackWhenTheLastEnds) {
  const Booked one = bookings_->Book(peer_, {At(1)});
  const Booked two = bookings_->Book(peer_, {At(2)});
  EXPECT_EQ(bookings_->JobsOn(peer_), 2U);
  End(one);
  EXPECT_EQ(First(), At(2)); // the other job still dials there
  End(two);
  EXPECT_EQ(bookings_->JobsOn(peer_), 0U);
  EXPECT_EQ(First(), std::nullopt); // as the first job found it: neither job's address
}

TEST_F(JobBookingsTest, AnAddressRegisteredMeanwhileStays) {
  const Booked booked = bookings_->Book(peer_, {At(1)});
  ASSERT_TRUE(Runtime().RegisterEndpoint(peer_, At(5)));
  End(booked);
  EXPECT_EQ(First(), At(5));
}

TEST_F(JobBookingsTest, AJobThatKeepsLeavesWhatTheJobsRegistered) {
  const Booked one = bookings_->Book(peer_, {At(1)});
  const Booked two = bookings_->Book(peer_, {At(2)});
  End(one, /*keep=*/true);
  End(two);
  EXPECT_EQ(First(), At(2));
}

TEST_F(JobBookingsTest, APutBackListTakesThePlaceOfTheAddressFirstBefore) {
  ASSERT_TRUE(Runtime().RegisterEndpoint(peer_, At(9)));
  const Booked booked = bookings_->Book(peer_, {At(1)}, std::vector<std::string>{At(7), At(8)});
  End(booked);
  EXPECT_EQ(First(), At(7));
}

TEST_F(JobBookingsTest, APutBackListIsAllTheKeyIsDialledAt) {
  ASSERT_TRUE(Runtime().RegisterEndpoints(peer_, {At(1), At(9)}));                        // proved: the host's own word
  const Booked booked = bookings_->Book(peer_, {At(1)}, std::vector<std::string>{At(7)}); // At(1) alone, proof kept
  std::optional<std::vector<std::string>> proved_tried;                                   // the dial's, once it failed
  const auto listening = Runtime().AddLinkEventListener([&](const pp::amp::LinkEvent& event) {
    if (event.dial_key == peer_ && event.kind == pp::amp::LinkEvent::Kind::DialFailed) {
      proved_tried = event.proved_addresses_tried;
    }
  });
  Runtime().PostToIo([this, booked] { // on the lane: the end is put back at once, then the key dialled
    booked->End();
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
    const Booked booked = bookings_->Book(peer_, {At(1)});
    const auto post_registration = [this] {
      Runtime().PostToIo([this] { (void)Runtime().RegisterEndpoint(peer_, At(5), pp::amp::AddressProof::Unproven); });
    };
    if (lands_first) {
      post_registration();
      booked->End(); // posted after it
    } else {
      booked->End();
      EXPECT_EQ(bookings_->JobsOn(peer_), 1U) << "off the lane, the end waits for the lane's turn";
      post_registration();
    }
    h_->PumpBoth();
    EXPECT_EQ(bookings_->JobsOn(peer_), 0U) << lands_first;
    EXPECT_EQ(First(), At(5)) << (lands_first ? "landed first: left to it" : "landed after: booked again");
  }
}

TEST_F(JobBookingsTest, AJobEndsOnce) {
  const Booked one = bookings_->Book(peer_, {At(1)});
  const Booked two = bookings_->Book(peer_, {At(2)});
  End(one);
  End(one, /*keep=*/true);
  EXPECT_EQ(bookings_->JobsOn(peer_), 1U);
  End(two);
  EXPECT_EQ(First(), std::nullopt) << "the second End neither ended the other job nor kept the key";
}

TEST_F(JobBookingsTest, ABookingLetGoUnendedEndsItsJobAsNotKept) {
  ASSERT_TRUE(Runtime().RegisterEndpoint(peer_, At(9)));
  Booked booked = bookings_->Book(peer_, {At(1)});
  booked.reset(); // a job's callback dropped uncalled
  EXPECT_EQ(bookings_->JobsOn(peer_), 1U) << "posted to the lane";
  h_->PumpBoth();
  EXPECT_EQ(bookings_->JobsOn(peer_), 0U);
  EXPECT_EQ(First(), At(9));

  Booked ended = bookings_->Book(peer_, {At(1)});
  const Booked other = bookings_->Book(peer_, {At(2)});
  End(ended);
  ended.reset();
  h_->PumpBoth();
  EXPECT_EQ(bookings_->JobsOn(peer_), 1U) << "an ended booking let go ends nothing more";
  End(other);
}

// Registered by anything else between two jobs: the later job finds it first and takes it as what the key gets back.
TEST_F(JobBookingsTest, AnAddressRegisteredBetweenTwoJobsIsPutBack) {
  const Booked one = bookings_->Book(peer_, {At(1)});
  ASSERT_TRUE(Runtime().RegisterEndpoint(peer_, At(5)));
  const Booked two = bookings_->Book(peer_, {At(2)});
  End(one);
  End(two);
  EXPECT_EQ(First(), At(5));

  // Behind it, what was to go back before: At(7), proved throughout, is tried after At(5).
  Runtime().UnregisterEndpoint(peer_);
  ASSERT_TRUE(Runtime().RegisterEndpoints(peer_, {At(7)}));
  const Booked listed = bookings_->Book(peer_, {At(7)}, std::vector<std::string>{At(7)});
  ASSERT_TRUE(Runtime().RegisterEndpoint(peer_, At(5), pp::amp::AddressProof::Unproven));
  const Booked later = bookings_->Book(peer_, {At(2)});
  End(listed);
  End(later);
  EXPECT_EQ(First(), At(5));
  EXPECT_EQ(ProvedTriedOnADial(), std::vector<std::string>{At(7)});
}

// A job with a put-back list and one without, on one key the host had at At(9): the list replaces what its job found
// when that job is first, and goes behind what the first job found when it comes later.
TEST_F(JobBookingsTest, AListJobAndAnotherOverlapInEitherOrder) {
  for (const bool list_first : {true, false}) {
    ASSERT_TRUE(Runtime().RegisterEndpoints(peer_, {At(9)}));
    const std::vector<std::string> list{At(7)};
    const Booked first = list_first ? bookings_->Book(peer_, {At(1)}, list) : bookings_->Book(peer_, {At(1)});
    const Booked second = list_first ? bookings_->Book(peer_, {At(2)}) : bookings_->Book(peer_, {At(2)}, list);
    End(first);
    End(second);
    EXPECT_EQ(bookings_->JobsOn(peer_), 0U);
    EXPECT_EQ(First(), list_first ? At(7) : At(9)) << list_first;
  }
}

// Off the lane, a Book is one lane turn: it waits for the turn running before it reads the book (so nothing on the
// lane runs between its read and its registrations), and holds nothing of its own meanwhile: the bookings answer.
TEST_F(JobBookingsTest, AnOffLaneBookWaitsForTheLanesTurn) {
  std::atomic<bool> release{false};
  std::atomic<bool> in_turn{false};
  std::thread lane_turn([&] {
    Runtime().IoExecutor()->RunAndWait([&] {
      in_turn = true;
      while (!release) {
        std::this_thread::yield();
      }
    });
  });
  while (!in_turn) {
    std::this_thread::yield();
  }
  std::atomic<bool> booked_yet{false};
  Booked booked;
  std::thread booker([&] {
    booked = bookings_->Book(peer_, {At(1)});
    booked_yet = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  std::atomic<bool> answered{false};
  size_t jobs_meanwhile = 99;
  std::thread reader([&] {
    jobs_meanwhile = bookings_->JobsOn(peer_);
    answered = true;
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!answered && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  const bool answered_in_turn = answered;
  const bool booked_in_turn = booked_yet;
  release = true; // whatever happened, the threads end
  lane_turn.join();
  booker.join();
  reader.join();
  EXPECT_TRUE(answered_in_turn) << "the waiting Book held the bookings";
  EXPECT_EQ(jobs_meanwhile, 0U) << "the Book ran during another lane turn";
  EXPECT_FALSE(booked_in_turn);
  EXPECT_EQ(bookings_->JobsOn(peer_), 1U);
  End(booked);
}

TEST_F(JobBookingsTest, OneRuntimeHasOneWhileItIsHeld) {
  const std::shared_ptr<JobBookings> one = JobBookings::Of(Runtime());
  EXPECT_EQ(JobBookings::Of(Runtime()), one);
  EXPECT_NE(JobBookings::Of(*h_->runtime_b), one);
  const Booked booked = one->Book(peer_, {At(1)});
  EXPECT_EQ(JobBookings::Of(Runtime())->JobsOn(peer_), 1U);
  End(booked);
}

} // namespace
} // namespace pp::mesh
