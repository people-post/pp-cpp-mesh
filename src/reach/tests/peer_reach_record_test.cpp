// What the mesh remembers about reaching each peer, from Amp's link events (docs/PEER_REACH.md § 4).
#include "mesh/reach/PeerReachRecord.h"

#include "amp/link/AdpMultiaddr.h"

#include <gtest/gtest.h>

namespace pp::mesh {
namespace {

using amp::LinkDropReason;
using amp::LinkEvent;

constexpr uint64_t kNet = 1;

LinkEvent Connected(const std::string& peer, amp::LinkPathKind path = amp::LinkPathKind::Direct) {
  LinkEvent e;
  e.kind = LinkEvent::Kind::Connected;
  e.peer_id = peer;
  e.dial_key = peer;
  e.path_kind = path;
  return e;
}

constexpr const char* kProved = "/ip4/203.0.113.9/udp/4001/adp/2";

// A failed dial that says something of its peer: it tried an address proved for it, and the host heard someone
// outside its own networks while it ran (each case below that says less sets it so).
LinkEvent DialFailed(const std::string& key, LinkDropReason reason, const std::string& peer_id = {}) {
  LinkEvent e;
  e.kind = LinkEvent::Kind::DialFailed;
  e.dial_key = key;
  e.peer_id = peer_id;
  e.reason = reason;
  e.proved_addresses_tried = {kProved};
  e.heard_outside = true;
  return e;
}

LinkEvent Lost(const std::string& peer, LinkDropReason reason, uint32_t keepalive_ms) {
  LinkEvent e;
  e.kind = LinkEvent::Kind::Dropped;
  e.peer_id = peer;
  e.reason = reason;
  e.was_connected = true;
  e.keepalive_interval_ms = keepalive_ms;
  e.heard_outside = true;
  return e;
}

TEST(PeerReachRecordTest, ConnectedIsLiveWithItsPath) {
  PeerReachRecord record;
  EXPECT_EQ(record.Facts("QmSeed", kNet).state, PeerReachState::Unknown);
  record.OnLinkEvent(Connected("QmSeed", amp::LinkPathKind::Carrier), 1000, kNet);
  const PeerReachFacts f = record.Facts("QmSeed", kNet);
  EXPECT_EQ(f.state, PeerReachState::Live);
  EXPECT_EQ(f.last_ok_ms, 1000);
  EXPECT_EQ(f.last_ok_path, PeerLinkKind::Relayed);
}

TEST(PeerReachRecordTest, ADialThatGotNoAnswerIsDownAndBacksOff) {
  PeerReachRecord record;
  record.OnLinkEvent(DialFailed("QmSeed", LinkDropReason::HandshakeTimeout), 0, kNet);
  PeerReachFacts f = record.Facts("QmSeed", kNet);
  EXPECT_EQ(f.state, PeerReachState::Down);
  EXPECT_EQ(f.last_failure, PeerReachFailure::NoAnswer);
  EXPECT_EQ(f.retry_at_ms, PeerReachRecord::kRetryFirstMs);
  EXPECT_FALSE(record.MayDial("QmSeed", PeerReachRecord::kRetryFirstMs - 1, kNet));
  EXPECT_TRUE(record.MayDial("QmSeed", PeerReachRecord::kRetryFirstMs, kNet));

  for (int i = 0; i < 5; ++i) {
    record.OnLinkEvent(DialFailed("QmSeed", LinkDropReason::HandshakeTimeout), 10, kNet);
  }
  f = record.Facts("QmSeed", kNet);
  EXPECT_EQ(f.retry_at_ms, 10 + PeerReachRecord::kRetryMaxMs) << "doubling, capped";
  EXPECT_EQ(f.down_since_ms, 0) << "down since the first miss";

  record.OnLinkEvent(Connected("QmSeed"), 20, kNet);
  f = record.Facts("QmSeed", kNet);
  EXPECT_EQ(f.state, PeerReachState::Live) << "back as soon as it connects (the peer dialed us, a refresh reached it)";
  EXPECT_EQ(f.fails_in_row, 0);
}

TEST(PeerReachRecordTest, ARefusalIsAShortRetry) {
  PeerReachRecord record;
  record.OnLinkEvent(DialFailed("QmBusy", LinkDropReason::HandshakeFailed), 0, kNet);
  EXPECT_EQ(record.Facts("QmBusy", kNet).last_failure, PeerReachFailure::Refused);
  EXPECT_TRUE(record.MayDial("QmBusy", PeerReachRecord::kRetryRefusedMs, kNet));
}

// A node that answered in another wire version stays out of dials for the longest retry, from the first time.
TEST(PeerReachRecordTest, AVersionMismatchIsTheLongestHoldDown) {
  PeerReachRecord record;
  record.OnLinkEvent(DialFailed("QmOld", LinkDropReason::VersionMismatch), 0, kNet);
  const auto facts = record.Facts("QmOld", kNet);
  EXPECT_EQ(facts.state, PeerReachState::Down);
  EXPECT_EQ(facts.last_failure, PeerReachFailure::VersionMismatch);
  EXPECT_STREQ(PeerReachFailureName(facts.last_failure), "version-mismatch");
  EXPECT_FALSE(record.MayDial("QmOld", PeerReachRecord::kRetryMaxMs - 1, kNet));
  EXPECT_TRUE(record.MayDial("QmOld", PeerReachRecord::kRetryMaxMs, kNet));
}

TEST(PeerReachRecordTest, OnlyALossThatMeansGoneCounts) {
  PeerReachRecord record;
  record.OnLinkEvent(Lost("QmIdle", LinkDropReason::ConnectionDead, 0), 0, kNet);
  EXPECT_EQ(record.Facts("QmIdle", kNet).state, PeerReachState::Unknown) << "a cold link timing out is idle";
  record.OnLinkEvent(Lost("QmClosed", LinkDropReason::ConnectionClosed, 10000), 0, kNet);
  EXPECT_EQ(record.Facts("QmClosed", kNet).state, PeerReachState::Unknown);
  record.OnLinkEvent(Lost("QmGone", LinkDropReason::ConnectionDead, 10000), 0, kNet);
  EXPECT_EQ(record.Facts("QmGone", kNet).last_failure, PeerReachFailure::KeepaliveLost);
  record.OnLinkEvent(Lost("QmNoRoute", LinkDropReason::TransportFailed, 0), 0, kNet);
  EXPECT_EQ(record.Facts("QmNoRoute", kNet).last_failure, PeerReachFailure::Unreachable);
  record.OnLinkEvent(DialFailed("QmRace", LinkDropReason::DualDialLost), 0, kNet);
  EXPECT_EQ(record.Facts("QmRace", kNet).state, PeerReachState::Unknown) << "it answered on the other dial";
  record.OnLinkEvent(Lost("QmSilent", LinkDropReason::Unresponsive, 0), 0, kNet);
  EXPECT_EQ(record.Facts("QmSilent", kNet).last_failure, PeerReachFailure::NoAnswer) << "it did not answer a probe";
}

// Work done for others (Amp's yielding work: a helped walk) marks nobody Down; its Connected still proves the peer up.
TEST(PeerReachRecordTest, YieldingWorksFailuresAndDropsAreNotTaken) {
  PeerReachRecord record;
  LinkEvent failed = DialFailed("QmTarget", LinkDropReason::HandshakeTimeout, "QmTarget");
  failed.yielding = true;
  record.OnLinkEvent(failed, 0, kNet);
  EXPECT_EQ(record.Facts("QmTarget", kNet).state, PeerReachState::Unknown) << "a helped walk's give-up";
  EXPECT_TRUE(record.MayDial("QmTarget", 0, kNet));
  LinkEvent lost = Lost("QmTaken", LinkDropReason::Unresponsive, 0);
  lost.yielding = true;
  record.OnLinkEvent(lost, 0, kNet);
  EXPECT_EQ(record.Facts("QmTaken", kNet).state, PeerReachState::Unknown) << "a helped walk's link drop";
  LinkEvent connected = Connected("QmUp");
  connected.yielding = true;
  record.OnLinkEvent(connected, 1000, kNet);
  EXPECT_EQ(record.Facts("QmUp", kNet).state, PeerReachState::Live) << "a handshake proves the peer up";
  record.OnLinkEvent(DialFailed("QmTarget", LinkDropReason::HandshakeTimeout, "QmTarget"), 0, kNet);
  EXPECT_EQ(record.Facts("QmTarget", kNet).state, PeerReachState::Down) << "the host's own failure is taken";
}

TEST(PeerReachRecordTest, AFailedDialNamesItsPeerOrNothing) {
  PeerReachRecord record;
  record.OnLinkEvent(DialFailed("account:abc", LinkDropReason::HandshakeTimeout, "QmBehindAlias"), 0, kNet);
  EXPECT_EQ(record.Facts("QmBehindAlias", kNet).state, PeerReachState::Down);
  record.OnLinkEvent(DialFailed("account:xyz", LinkDropReason::HandshakeTimeout), 0, kNet);
  EXPECT_EQ(record.Size(), 1u) << "an alias with no known PeerId names no peer";
}

TEST(PeerReachRecordTest, ADownMarkBelongsToItsNetwork) {
  PeerReachRecord record;
  record.OnLinkEvent(DialFailed("QmSeed", LinkDropReason::HandshakeTimeout), 0, kNet);
  EXPECT_EQ(record.Facts("QmSeed", kNet + 1).state, PeerReachState::Unknown) << "judged on the old network";
  EXPECT_TRUE(record.MayDial("QmSeed", 0, kNet + 1));
  record.OnLinkEvent(DialFailed("QmSeed", LinkDropReason::HandshakeTimeout), 5, kNet + 1);
  EXPECT_EQ(record.Facts("QmSeed", kNet + 1).fails_in_row, 1) << "a fresh count on the new network";
}

// Only this host's own completed dial, or its configuration, proves an address: a dial that tried only addresses
// another peer named may have gone to someone else, and says nothing of the peer (docs/PEER_REACH.md § 4.2a).
TEST(PeerReachRecordTest, ADialAtNoProvedAddressMarksNothing) {
  PeerReachRecord record;
  LinkEvent failed = DialFailed("QmNamed", LinkDropReason::HandshakeTimeout);
  failed.proved_addresses_tried.clear();
  record.OnLinkEvent(failed, 0, kNet);
  EXPECT_EQ(record.Facts("QmNamed", kNet).state, PeerReachState::Unknown);
  EXPECT_EQ(record.Size(), 0u) << "not even touched";
  record.OnLinkEvent(Connected("QmNamed"), 10, kNet);
  record.OnLinkEvent(failed, 20, kNet);
  EXPECT_EQ(record.Facts("QmNamed", kNet).state, PeerReachState::Live) << "what it had stays";
  EXPECT_EQ(record.Stats().failures_not_taken_unproven, 2u);
  EXPECT_EQ(record.Stats().failures_taken, 0u);
}

// Silence, or an error of this host's, while the host heard nobody outside its own networks says nothing of the peer:
// this host's own way out may be what failed. So for a dial nobody answered, one the network refused (no Close), and
// a lost link.
TEST(PeerReachRecordTest, ASilenceWhileNobodyOutsideWasHeardMarksNothing) {
  PeerReachRecord record;
  for (const LinkDropReason reason : {LinkDropReason::HandshakeTimeout, LinkDropReason::TransportFailed}) {
    LinkEvent failed = DialFailed("QmSeed", reason);
    failed.heard_outside = false;
    record.OnLinkEvent(failed, 0, kNet);
  }
  EXPECT_EQ(record.Facts("QmSeed", kNet).state, PeerReachState::Unknown);
  record.OnLinkEvent(Connected("QmLinked"), 0, kNet);
  LinkEvent lost = Lost("QmLinked", LinkDropReason::ConnectionDead, 10000);
  lost.heard_outside = false;
  record.OnLinkEvent(lost, 10, kNet);
  EXPECT_EQ(record.Facts("QmLinked", kNet).state, PeerReachState::Live);
  EXPECT_EQ(record.Stats().failures_not_taken_nobody_heard, 3u);
  EXPECT_EQ(record.Stats().failures_taken, 0u);

  record.OnLinkEvent(DialFailed("QmSeed", LinkDropReason::HandshakeTimeout), 20, kNet);
  EXPECT_EQ(record.Facts("QmSeed", kNet).state, PeerReachState::Down) << "someone outside heard: taken";
  EXPECT_EQ(record.Facts("QmSeed", kNet).fails_in_row, 1) << "the ones not taken counted nothing";
  EXPECT_EQ(record.Stats().failures_taken, 1u);
}

// An answer from the address a dial tried (a refusal by its Close, a failed handshake, another version) proves the
// network worked: it is taken though nobody outside was heard during the dial. An empty Close reads as silence.
TEST(PeerReachRecordTest, AnAnswerIsTakenThoughNobodyOutsideWasHeard) {
  struct Answer {
    std::string peer;
    LinkDropReason reason;
    adp::CloseReason close;
    PeerReachFailure failure;
  };
  const std::vector<Answer> answers = {
      {"QmFull", LinkDropReason::TransportFailed, adp::CloseReason::TableFull, PeerReachFailure::Refused},
      {"QmAdmits", LinkDropReason::TransportFailed, adp::CloseReason::Admission, PeerReachFailure::Refused},
      {"QmGoing", LinkDropReason::TransportFailed, adp::CloseReason::Shutdown, PeerReachFailure::Unreachable},
      {"QmFailed", LinkDropReason::HandshakeFailed, adp::CloseReason::Unspecified, PeerReachFailure::Refused},
      {"QmOther", LinkDropReason::HandshakeFailed, adp::CloseReason::HandshakeFailed, PeerReachFailure::Refused},
      {"QmOld", LinkDropReason::VersionMismatch, adp::CloseReason::Unspecified, PeerReachFailure::VersionMismatch},
      {"QmOldMsh", LinkDropReason::VersionMismatch, adp::CloseReason::UnsupportedMshVersion,
       PeerReachFailure::VersionMismatch},
  };
  PeerReachRecord record;
  for (const Answer& answer : answers) {
    LinkEvent failed = DialFailed(answer.peer, answer.reason);
    failed.peer_close_reason = answer.close;
    failed.heard_outside = false;
    record.OnLinkEvent(failed, 0, kNet);
    const PeerReachFacts facts = record.Facts(answer.peer, kNet);
    EXPECT_EQ(facts.state, PeerReachState::Down) << answer.peer;
    EXPECT_EQ(facts.last_failure, answer.failure) << answer.peer;
    EXPECT_EQ(facts.failed_at, failed.proved_addresses_tried) << answer.peer;
  }
  EXPECT_EQ(record.Facts("QmFull", kNet).retry_at_ms, PeerReachRecord::kRetryRefusedMs) << "a full table: a short hold";
  EXPECT_EQ(record.Stats().failures_taken, answers.size());
  EXPECT_EQ(record.Stats().failures_not_taken_nobody_heard, 0u);

  LinkEvent empty_close = DialFailed("QmEmpty", LinkDropReason::TransportFailed); // a v6.0.0 peer's Close
  empty_close.heard_outside = false;
  record.OnLinkEvent(empty_close, 0, kNet);
  EXPECT_EQ(record.Facts("QmEmpty", kNet).state, PeerReachState::Unknown);

  LinkEvent unproven = DialFailed("QmNamed", LinkDropReason::VersionMismatch); // an answer at no proved address
  unproven.proved_addresses_tried.clear();
  record.OnLinkEvent(unproven, 0, kNet);
  EXPECT_EQ(record.Facts("QmNamed", kNet).state, PeerReachState::Unknown);
  EXPECT_EQ(record.Stats().failures_not_taken_unproven, 1u);
}

// A carried link's loss proves nothing of the peer (Amp never says someone outside was heard for one; even if it did).
TEST(PeerReachRecordTest, ACarriedLinksLossMarksNothing) {
  PeerReachRecord record;
  record.OnLinkEvent(Connected("QmFar", amp::LinkPathKind::Carrier), 0, kNet);
  LinkEvent lost = Lost("QmFar", LinkDropReason::ConnectionDead, 10000);
  lost.path_kind = amp::LinkPathKind::Carrier;
  record.OnLinkEvent(lost, 10, kNet);
  EXPECT_EQ(record.Facts("QmFar", kNet).state, PeerReachState::Live);
  EXPECT_EQ(record.Stats().failures_not_taken_carried, 1u);
  EXPECT_EQ(record.Stats().failures_not_taken_nobody_heard, 0u) << "counted apart";
}

// What a failure taken was at: a failed dial's proved addresses tried, in order; a lost link's address when this host
// dialled it; nothing for a link the peer made (its source is not where it listens).
TEST(PeerReachRecordTest, AFailureKeepsWhereItFailed) {
  PeerReachRecord record;
  LinkEvent failed = DialFailed("QmTwo", LinkDropReason::HandshakeTimeout);
  failed.proved_addresses_tried = {"/ip4/203.0.113.1/udp/1/adp/2", "/ip4/203.0.113.2/udp/2/adp/2"};
  record.OnLinkEvent(failed, 0, kNet);
  EXPECT_EQ(record.Facts("QmTwo", kNet).failed_at, failed.proved_addresses_tried);

  const auto remote = pp::adp::IpEndpoint::V4(203, 0, 113, 7, 4001);
  LinkEvent ours = Lost("QmDialled", LinkDropReason::ConnectionDead, 10000);
  ours.outbound = true;
  ours.remote = remote;
  record.OnLinkEvent(ours, 0, kNet);
  const auto expected = amp::FormatAdpMultiaddr(remote, "QmDialled");
  ASSERT_TRUE(expected);
  EXPECT_EQ(record.Facts("QmDialled", kNet).failed_at, std::vector<std::string>{expected.value()});

  LinkEvent theirs = Lost("QmCalledIn", LinkDropReason::ConnectionDead, 10000);
  theirs.remote = remote;
  record.OnLinkEvent(theirs, 0, kNet);
  EXPECT_EQ(record.Facts("QmCalledIn", kNet).state, PeerReachState::Down);
  EXPECT_TRUE(record.Facts("QmCalledIn", kNet).failed_at.empty());
}

TEST(PeerReachRecordTest, ItStaysBounded) {
  PeerReachRecord record;
  for (size_t i = 0; i < PeerReachRecord::kMaxPeers + 10; ++i) {
    record.OnLinkEvent(Connected("Qm" + std::to_string(i)), static_cast<int64_t>(i), kNet);
  }
  EXPECT_EQ(record.Size(), PeerReachRecord::kMaxPeers);
  EXPECT_EQ(record.Facts("Qm0", kNet).state, PeerReachState::Unknown) << "the oldest went first";
  EXPECT_EQ(record.Facts("Qm" + std::to_string(PeerReachRecord::kMaxPeers + 9), kNet).state, PeerReachState::Live);
}

} // namespace
} // namespace pp::mesh
