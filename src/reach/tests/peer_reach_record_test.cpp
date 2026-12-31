// What the mesh remembers about reaching each peer, from Amp's link events (docs/PEER_REACH.md § 4).
#include "mesh/reach/PeerReachRecord.h"

#include "amp/link/AdpMultiaddr.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <limits>
#include <optional>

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

// A failed dial an address proved for the peer answered (LinkEvent::proved_answer), heard nobody outside; its last
// attempt's reason is the event's `reason`, which may be another attempt's.
LinkEvent Answered(const std::string& peer, amp::DialAnswerKind kind,
                   adp::CloseReason close = adp::CloseReason::Unspecified,
                   LinkDropReason reason = LinkDropReason::HandshakeTimeout) {
  LinkEvent e = DialFailed(peer, reason);
  e.heard_outside = false;
  amp::DialAnswer answer;
  answer.address = kProved;
  answer.kind = kind;
  answer.peer_close_reason = close;
  e.proved_answer = answer;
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
  record.OnLinkEvent(Answered("QmBusy", amp::DialAnswerKind::Close, adp::CloseReason::TableFull), 0, kNet);
  EXPECT_EQ(record.Facts("QmBusy", kNet).last_failure, PeerReachFailure::Refused);
  EXPECT_TRUE(record.MayDial("QmBusy", PeerReachRecord::kRetryRefusedMs, kNet));
}

// A node that answered in another wire version stays out of dials for the longest retry, from the first time.
TEST(PeerReachRecordTest, AVersionMismatchIsTheLongestHoldDown) {
  PeerReachRecord record;
  record.OnLinkEvent(Answered("QmOld", amp::DialAnswerKind::VersionReply), 0, kNet);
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

// What a proved address answered sets the hold, by its kind and its Close's reason together, never by the event's
// reason (another attempt's, maybe): another version holds longest, every other answer is the short hold (the peer is
// there). Each is taken though nobody outside was heard, at the answer's address (docs/PEER_REACH.md § 4.2a).
TEST(PeerReachRecordTest, AProvedAnswerSetsTheHoldByWhatItSaid) {
  using Kind = amp::DialAnswerKind;
  using Close = adp::CloseReason;
  struct Row {
    std::string peer;
    Kind kind;
    Close close;
    std::optional<uint8_t> unknown_close;
    LinkDropReason reason; // the event's: the last attempt's
    PeerReachFailure failure;
    int64_t hold_ms;
  };
  constexpr int64_t kShort = PeerReachRecord::kRetryRefusedMs;
  constexpr int64_t kVersion = PeerReachRecord::kRetryMaxMs;
  const std::vector<Row> rows = {
      {"QmVersion",
       Kind::VersionReply,
       Close::Unspecified,
       {},
       LinkDropReason::VersionMismatch,
       PeerReachFailure::VersionMismatch,
       kVersion},
      {"QmMsh",
       Kind::Close,
       Close::UnsupportedMshVersion,
       {},
       LinkDropReason::VersionMismatch,
       PeerReachFailure::VersionMismatch,
       kVersion},
      {"QmFull", Kind::Close, Close::TableFull, {}, LinkDropReason::TransportFailed, PeerReachFailure::Refused, kShort},
      {"QmAdmits",
       Kind::Close,
       Close::Admission,
       {},
       LinkDropReason::TransportFailed,
       PeerReachFailure::Refused,
       kShort},
      {"QmGoing", Kind::Close, Close::Shutdown, {}, LinkDropReason::TransportFailed, PeerReachFailure::Refused, kShort},
      {"QmEmpty",
       Kind::Close,
       Close::Unspecified,
       {},
       LinkDropReason::TransportFailed,
       PeerReachFailure::Refused,
       kShort},
      {"QmNewer", Kind::Close, Close::Unspecified, uint8_t{0x7f}, LinkDropReason::TransportFailed,
       PeerReachFailure::Refused, kShort},
      {"QmItsSide",
       Kind::Close,
       Close::HandshakeFailed,
       {},
       LinkDropReason::HandshakeFailed,
       PeerReachFailure::Refused,
       kShort},
      {"QmGarbled",
       Kind::HandshakeMessage,
       Close::Unspecified,
       {},
       LinkDropReason::HandshakeFailed,
       PeerReachFailure::Refused,
       kShort},
      {"QmSomeoneElse",
       Kind::OtherIdentity,
       Close::Unspecified,
       {},
       LinkDropReason::HandshakeFailed,
       PeerReachFailure::Refused,
       kShort},
      // The event's reason is a later attempt's (an unproven address's answer, a silence): the answer still decides.
      {"QmFullThenOld",
       Kind::Close,
       Close::TableFull,
       {},
       LinkDropReason::VersionMismatch,
       PeerReachFailure::Refused,
       kShort},
      {"QmOldThenSilent",
       Kind::VersionReply,
       Close::Unspecified,
       {},
       LinkDropReason::HandshakeTimeout,
       PeerReachFailure::VersionMismatch,
       kVersion},
  };
  PeerReachRecord record;
  for (const Row& row : rows) {
    LinkEvent failed = Answered(row.peer, row.kind, row.close, row.reason);
    failed.proved_answer->unknown_close_reason = row.unknown_close;
    record.OnLinkEvent(failed, 0, kNet);
    const PeerReachFacts facts = record.Facts(row.peer, kNet);
    EXPECT_EQ(facts.state, PeerReachState::Down) << row.peer;
    EXPECT_EQ(facts.last_failure, row.failure) << row.peer;
    EXPECT_EQ(facts.retry_at_ms, row.hold_ms) << row.peer;
    EXPECT_EQ(facts.failed_at, std::vector<std::string>{kProved}) << row.peer;
  }
  EXPECT_EQ(record.Stats().failures_taken, rows.size());
  EXPECT_EQ(record.Stats().failures_taken_answers, rows.size());
  EXPECT_EQ(record.Stats().failures_not_taken_nobody_heard, 0u);
}

// No proved address answered: what the event's reason and Close say came from an unproven address, or from this host,
// and is judged as silence. An answer at an unproven address, then a proved one silent, marks nothing while nobody
// outside was heard, and is a silence's hold when someone was.
TEST(PeerReachRecordTest, AnAnswerAtAnUnprovenAddressIsJudgedAsSilence) {
  struct Case {
    std::string peer;
    LinkDropReason reason;
    adp::CloseReason close;
  };
  const std::vector<Case> cases = {
      {"QmOld", LinkDropReason::VersionMismatch, adp::CloseReason::Unspecified},
      {"QmOldMsh", LinkDropReason::VersionMismatch, adp::CloseReason::UnsupportedMshVersion},
      {"QmFull", LinkDropReason::TransportFailed, adp::CloseReason::TableFull},
      {"QmFailed", LinkDropReason::HandshakeFailed, adp::CloseReason::HandshakeFailed},
      {"QmThenSilent", LinkDropReason::HandshakeTimeout, adp::CloseReason::Unspecified},
  };
  PeerReachRecord record;
  for (const Case& c : cases) {
    LinkEvent failed = DialFailed(c.peer, c.reason);
    failed.peer_close_reason = c.close;
    failed.heard_outside = false;
    record.OnLinkEvent(failed, 0, kNet);
    EXPECT_EQ(record.Facts(c.peer, kNet).state, PeerReachState::Unknown) << c.peer;
  }
  EXPECT_EQ(record.Stats().failures_not_taken_nobody_heard, cases.size());
  EXPECT_EQ(record.Stats().failures_taken, 0u);

  for (const Case& c : cases) {
    LinkEvent failed = DialFailed(c.peer, c.reason);
    failed.peer_close_reason = c.close;
    record.OnLinkEvent(failed, 0, kNet);
    const PeerReachFacts facts = record.Facts(c.peer, kNet);
    EXPECT_EQ(facts.state, PeerReachState::Down) << c.peer;
    EXPECT_NE(facts.last_failure, PeerReachFailure::Refused) << c.peer;
    EXPECT_NE(facts.last_failure, PeerReachFailure::VersionMismatch) << c.peer;
    EXPECT_EQ(facts.retry_at_ms, PeerReachRecord::kRetryFirstMs) << c.peer << ": a silence's hold";
  }
  EXPECT_EQ(record.Stats().failures_taken_answers, 0u);
}

// A proved address answered, then the dial went on to others that stayed silent (a proved one, an unproven candidate):
// the answer is taken at its own address alone, not at every address the dial tried.
TEST(PeerReachRecordTest, AProvedAnswerIsTakenAtItsAddressAlone) {
  constexpr const char* kAnswering = "/ip4/203.0.113.10/udp/4001/adp/2";
  PeerReachRecord record;
  LinkEvent failed = Answered("QmSeed", amp::DialAnswerKind::Close, adp::CloseReason::TableFull);
  failed.proved_addresses_tried = {kProved, kAnswering};
  failed.proved_answer->address = kAnswering;
  record.OnLinkEvent(failed, 0, kNet);
  const PeerReachFacts facts = record.Facts("QmSeed", kNet);
  EXPECT_EQ(facts.state, PeerReachState::Down);
  EXPECT_EQ(facts.last_failure, PeerReachFailure::Refused);
  EXPECT_EQ(facts.failed_at, std::vector<std::string>{kAnswering});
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

// A dial answered from another address: Connected at the address dialed, then PathChanged to the answering one. A
// path change says nothing of reach: the peer stays Live with its path, no failure, and a path change alone touches
// nobody.
TEST(PeerReachRecordTest, APathChangeAfterConnectedLeavesThePeerLive) {
  PeerReachRecord record;
  LinkEvent connected = Connected("QmMoved");
  connected.outbound = true;
  connected.remote = pp::adp::IpEndpoint::V4(203, 0, 113, 10, 1000);
  record.OnLinkEvent(connected, 1000, kNet);
  LinkEvent moved;
  moved.kind = LinkEvent::Kind::PathChanged;
  moved.peer_id = "QmMoved";
  moved.dial_key = "QmMoved";
  moved.outbound = true;
  moved.previous_remote = connected.remote;
  moved.remote = pp::adp::IpEndpoint::V4(203, 0, 113, 11, 1100);
  moved.heard_outside = true;
  record.OnLinkEvent(moved, 1010, kNet);
  const PeerReachFacts f = record.Facts("QmMoved", kNet);
  EXPECT_EQ(f.state, PeerReachState::Live);
  EXPECT_EQ(f.last_ok_ms, 1000) << "the path change is not a new connection";
  EXPECT_EQ(f.last_ok_path, PeerLinkKind::Direct);
  EXPECT_EQ(f.last_failure, PeerReachFailure::None);
  EXPECT_TRUE(f.failed_at.empty());

  moved.peer_id = "QmOnlyMoved";
  moved.dial_key = "QmOnlyMoved";
  record.OnLinkEvent(moved, 1020, kNet);
  EXPECT_EQ(record.Size(), 1u) << "a path change alone touches nobody";
  const PeerReachRecordStats stats = record.Stats();
  EXPECT_EQ(stats.failures_taken + stats.failures_not_taken_unproven + stats.failures_not_taken_nobody_heard +
                stats.failures_not_taken_carried,
            0u);
}

// A dial at a proved address, not carried, no answer, nobody outside heard: exactly what would have been taken had
// someone outside been heard. The record keeps when, as a fact (docs/PEER_REACH.md § 4.2a).
LinkEvent Unanswered(const std::string& peer, LinkDropReason reason = LinkDropReason::HandshakeTimeout) {
  LinkEvent e = DialFailed(peer, reason);
  e.heard_outside = false;
  return e;
}

// A dial nobody outside was heard during is kept as when it went unanswered, and is no verdict: no state, no hold, no
// failure, still dialled.
TEST(PeerReachRecordTest, AnUnansweredDialIsAFactNotAVerdict) {
  PeerReachRecord record;
  EXPECT_EQ(record.Facts("QmSeed", kNet).unanswered_at_ms, 0) << "none";
  record.OnLinkEvent(Unanswered("QmSeed"), 1000, kNet);
  PeerReachFacts f = record.Facts("QmSeed", kNet);
  EXPECT_EQ(f.unanswered_at_ms, 1000);
  EXPECT_EQ(f.state, PeerReachState::Unknown);
  EXPECT_EQ(f.retry_at_ms, 0);
  EXPECT_EQ(f.fails_in_row, 0);
  EXPECT_EQ(f.last_fail_ms, 0);
  EXPECT_EQ(f.last_failure, PeerReachFailure::None);
  EXPECT_TRUE(f.failed_at.empty());
  EXPECT_TRUE(record.MayDial("QmSeed", 1000, kNet));
  EXPECT_EQ(record.Stats().failures_taken, 0u);
  EXPECT_EQ(record.Stats().failures_not_taken_nobody_heard, 1u);

  record.OnLinkEvent(Unanswered("QmSeed", LinkDropReason::TransportFailed), 2000, kNet);
  EXPECT_EQ(record.Facts("QmSeed", kNet).unanswered_at_ms, 2000) << "the last one";

  record.OnLinkEvent(Connected("QmLinked"), 0, kNet);
  LinkEvent lost = Lost("QmLinked", LinkDropReason::ConnectionDead, 10000);
  lost.heard_outside = false;
  record.OnLinkEvent(lost, 10, kNet);
  EXPECT_EQ(record.Facts("QmLinked", kNet).unanswered_at_ms, 0) << "a lost link is no dial";
}

// The other failures not taken say less than that, and set nothing: a dial at unproven addresses alone, a carried
// dial, a yielding dial, a dial that lost a dual dial. None of them even touches the record.
TEST(PeerReachRecordTest, OnlyAnUnansweredDialAtAProvedAddressSetsUnansweredAt) {
  PeerReachRecord record;
  LinkEvent unproven = Unanswered("QmNamed");
  unproven.proved_addresses_tried.clear();
  record.OnLinkEvent(unproven, 1000, kNet);
  EXPECT_EQ(record.Facts("QmNamed", kNet).unanswered_at_ms, 0) << "unproven addresses only";
  LinkEvent carried = Unanswered("QmFar");
  carried.path_kind = amp::LinkPathKind::Carrier;
  record.OnLinkEvent(carried, 1000, kNet);
  EXPECT_EQ(record.Facts("QmFar", kNet).unanswered_at_ms, 0) << "carried";
  LinkEvent yielding = Unanswered("QmTarget");
  yielding.yielding = true;
  record.OnLinkEvent(yielding, 1000, kNet);
  EXPECT_EQ(record.Facts("QmTarget", kNet).unanswered_at_ms, 0) << "work done for others";
  record.OnLinkEvent(Unanswered("QmRace", LinkDropReason::DualDialLost), 1000, kNet);
  EXPECT_EQ(record.Facts("QmRace", kNet).unanswered_at_ms, 0) << "it answered on the other dial";
  EXPECT_EQ(record.Size(), 0u) << "not even touched";
  const PeerReachRecordStats stats = record.Stats();
  EXPECT_EQ(stats.failures_not_taken_unproven, 1u);
  EXPECT_EQ(stats.failures_not_taken_carried, 1u);
  EXPECT_EQ(stats.failures_not_taken_nobody_heard, 0u);
}

// A failure taken (silence while someone outside was heard, a proved answer) leaves the fact as it was: Down says more.
TEST(PeerReachRecordTest, AFailureTakenLeavesUnansweredAtAlone) {
  PeerReachRecord record;
  record.OnLinkEvent(Unanswered("QmSeed"), 1000, kNet);
  record.OnLinkEvent(DialFailed("QmSeed", LinkDropReason::HandshakeTimeout), 2000, kNet);
  PeerReachFacts f = record.Facts("QmSeed", kNet);
  EXPECT_EQ(f.state, PeerReachState::Down);
  EXPECT_EQ(f.unanswered_at_ms, 1000);
  record.OnLinkEvent(Answered("QmSeed", amp::DialAnswerKind::Close, adp::CloseReason::TableFull), 3000, kNet);
  f = record.Facts("QmSeed", kNet);
  EXPECT_EQ(f.last_failure, PeerReachFailure::Refused);
  EXPECT_EQ(f.unanswered_at_ms, 1000);

  record.OnLinkEvent(DialFailed("QmOther", LinkDropReason::HandshakeTimeout), 2000, kNet);
  EXPECT_EQ(record.Facts("QmOther", kNet).unanswered_at_ms, 0) << "a failure taken sets nothing";
}

// Any Connected clears it: one this host dialled, one the peer dialled.
TEST(PeerReachRecordTest, AConnectClearsUnansweredAt) {
  PeerReachRecord record;
  for (const bool outbound : {true, false}) {
    record.OnLinkEvent(Unanswered("QmSeed"), 1000, kNet);
    ASSERT_EQ(record.Facts("QmSeed", kNet).unanswered_at_ms, 1000);
    LinkEvent connected = Connected("QmSeed");
    connected.outbound = outbound;
    record.OnLinkEvent(connected, 2000, kNet);
    EXPECT_EQ(record.Facts("QmSeed", kNet).unanswered_at_ms, 0) << (outbound ? "outbound" : "inbound");
  }
}

// Like a Down mark, it belongs to the network it was set on: on another it reads 0 (the old network may be what did not
// answer). Set again on the new network, it reads there.
TEST(PeerReachRecordTest, UnansweredAtBelongsToItsNetwork) {
  PeerReachRecord record;
  record.OnLinkEvent(Unanswered("QmSeed"), 1000, kNet);
  EXPECT_EQ(record.Facts("QmSeed", kNet + 1).unanswered_at_ms, 0) << "heard on the old network";
  EXPECT_EQ(record.Facts("QmSeed", kNet).unanswered_at_ms, 1000) << "as of the network it was set on";
  record.OnLinkEvent(Unanswered("QmSeed"), 2000, kNet + 1);
  EXPECT_EQ(record.Facts("QmSeed", kNet + 1).unanswered_at_ms, 2000);
  EXPECT_EQ(record.Facts("QmSeed", kNet).unanswered_at_ms, 0);
}

// What a failed dial at proved addresses tried is kept, and when, whatever the record made of it: taken (silence while
// someone outside was heard, a proved answer) or not taken because nobody outside was heard. A dial that tried no
// proved address, a carried one, a yielding one, one that lost a dual dial keep nothing. It judges nothing: an
// unanswered dial leaves the peer as it was.
TEST(PeerReachRecordTest, AFailedDialsProvedAddressesAreKeptTakenOrNot) {
  PeerReachRecord record;
  EXPECT_TRUE(record.Facts("QmSeed", kNet).dial_failed_at.empty()) << "none";
  record.OnLinkEvent(Unanswered("QmSeed"), 1000, kNet);
  PeerReachFacts f = record.Facts("QmSeed", kNet);
  EXPECT_EQ(f.dial_failed_at, std::vector<std::string>{kProved}) << "nobody outside heard";
  EXPECT_EQ(f.dial_failed_at_ms, 1000);
  EXPECT_EQ(f.state, PeerReachState::Unknown) << "not a verdict";
  record.OnLinkEvent(DialFailed("QmSeed", LinkDropReason::HandshakeTimeout), 2000, kNet);
  f = record.Facts("QmSeed", kNet);
  EXPECT_EQ(f.dial_failed_at, std::vector<std::string>{kProved}) << "taken";
  EXPECT_EQ(f.dial_failed_at_ms, 2000);
  record.OnLinkEvent(Answered("QmSeed", amp::DialAnswerKind::Close, adp::CloseReason::TableFull), 3000, kNet);
  EXPECT_EQ(record.Facts("QmSeed", kNet).dial_failed_at_ms, 3000) << "a proved answer";

  LinkEvent unproven = Unanswered("QmNamed");
  unproven.proved_addresses_tried.clear();
  record.OnLinkEvent(unproven, 1000, kNet);
  EXPECT_EQ(record.Facts("QmNamed", kNet).dial_failed_at_ms, 0) << "unproven addresses only";
  LinkEvent carried = DialFailed("QmFar", LinkDropReason::HandshakeTimeout);
  carried.path_kind = amp::LinkPathKind::Carrier;
  record.OnLinkEvent(carried, 1000, kNet);
  EXPECT_EQ(record.Facts("QmFar", kNet).dial_failed_at_ms, 0) << "carried";
  LinkEvent yielding = DialFailed("QmTarget", LinkDropReason::HandshakeTimeout);
  yielding.yielding = true;
  record.OnLinkEvent(yielding, 1000, kNet);
  EXPECT_EQ(record.Facts("QmTarget", kNet).dial_failed_at_ms, 0) << "work done for others";
  record.OnLinkEvent(DialFailed("QmRace", LinkDropReason::DualDialLost), 1000, kNet);
  EXPECT_EQ(record.Facts("QmRace", kNet).dial_failed_at_ms, 0) << "it answered on the other dial";
}

// Any Connected clears it, and it belongs to the network it was set on.
TEST(PeerReachRecordTest, AConnectOrANetworkChangeClearsWhatADialFailedAt) {
  PeerReachRecord record;
  record.OnLinkEvent(Unanswered("QmSeed"), 1000, kNet);
  EXPECT_TRUE(record.Facts("QmSeed", kNet + 1).dial_failed_at.empty()) << "set on the old network";
  EXPECT_EQ(record.Facts("QmSeed", kNet + 1).dial_failed_at_ms, 0);
  ASSERT_EQ(record.Facts("QmSeed", kNet).dial_failed_at_ms, 1000);
  record.OnLinkEvent(Connected("QmSeed"), 2000, kNet);
  EXPECT_TRUE(record.Facts("QmSeed", kNet).dial_failed_at.empty());
  EXPECT_EQ(record.Facts("QmSeed", kNet).dial_failed_at_ms, 0);
}

// It holds the clock's value as given, the type's largest included; 0 is none.
TEST(PeerReachRecordTest, UnansweredAtHoldsTheClocksValue) {
  constexpr int64_t kLast = std::numeric_limits<int64_t>::max();
  PeerReachRecord record;
  record.OnLinkEvent(Unanswered("QmFirst"), 1, kNet);
  EXPECT_EQ(record.Facts("QmFirst", kNet).unanswered_at_ms, 1);
  record.OnLinkEvent(Unanswered("QmLast"), kLast, kNet);
  EXPECT_EQ(record.Facts("QmLast", kNet).unanswered_at_ms, kLast);
  EXPECT_EQ(record.Facts("QmLast", kNet).state, PeerReachState::Unknown);
  EXPECT_TRUE(record.MayDial("QmLast", kLast, kNet));
  record.OnLinkEvent(Connected("QmUp"), 1, kNet);
  EXPECT_EQ(record.Facts("QmUp", kNet).unanswered_at_ms, 0) << "none";
  EXPECT_EQ(record.Facts("QmNever", kNet).unanswered_at_ms, 0) << "none";
}

// A dial that sets the fact keeps its peer like any event does: under the same bound, the oldest dropped first, and it
// counts as the peer's latest event.
TEST(PeerReachRecordTest, AnUnansweredDialStaysUnderTheBound) {
  PeerReachRecord record;
  for (size_t i = 0; i < PeerReachRecord::kMaxPeers; ++i) {
    record.OnLinkEvent(Connected("Qm" + std::to_string(i)), static_cast<int64_t>(i), kNet);
  }
  record.OnLinkEvent(Unanswered("QmNew"), 1000, kNet);
  EXPECT_EQ(record.Size(), PeerReachRecord::kMaxPeers);
  EXPECT_EQ(record.Facts("Qm0", kNet).state, PeerReachState::Unknown) << "the oldest went";
  EXPECT_EQ(record.Facts("QmNew", kNet).unanswered_at_ms, 1000);
  record.OnLinkEvent(Unanswered("Qm1"), 2000, kNet);
  record.OnLinkEvent(Connected("QmLater"), 3000, kNet);
  EXPECT_EQ(record.Size(), PeerReachRecord::kMaxPeers);
  EXPECT_EQ(record.Facts("Qm1", kNet).unanswered_at_ms, 2000) << "touched by its dial: kept";
  EXPECT_EQ(record.Facts("Qm2", kNet).state, PeerReachState::Unknown) << "the oldest now";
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

// A failed attempt of a dial of this host's: outbound, direct, at `remote` (Amp drops the attempt's link, never
// connected).
LinkEvent AttemptEnded(const std::string& key, const adp::IpEndpoint& remote, amp::LinkHandle handle = {}) {
  LinkEvent e;
  e.kind = LinkEvent::Kind::Dropped;
  e.handle = handle;
  e.dial_key = key;
  e.outbound = true;
  e.remote = remote;
  e.reason = LinkDropReason::HandshakeTimeout;
  return e;
}

std::string At(const adp::IpEndpoint& remote, const std::string& peer) {
  return amp::FormatAdpMultiaddr(remote, peer).value();
}

// Every address a dial of this host's went to and failed at is kept, proved or not, with when: an IPv4 address carried
// in IPv6 as its IPv4 one, the latest failure once per address, the last kMaxTried. A yielding attempt (work done for
// others), a carried one, an inbound one, one with no address keep nothing.
TEST(PeerReachRecordTest, EveryAddressADialTriedIsKeptProvedOrNot) {
  PeerReachRecord record;
  const adp::IpEndpoint old = adp::IpEndpoint::V4(198, 51, 100, 2, 4001);
  const adp::IpEndpoint other = adp::IpEndpoint::V4(198, 51, 100, 3, 4001);
  record.OnLinkEvent(AttemptEnded("QmPeer", old), 1000, kNet);
  std::array<uint8_t, 16> mapped{};
  mapped[10] = 0xff;
  mapped[11] = 0xff;
  mapped[12] = 198;
  mapped[13] = 51;
  mapped[14] = 100;
  mapped[15] = 3;
  record.OnLinkEvent(AttemptEnded("QmPeer", adp::IpEndpoint::V6(mapped, 4001)), 1100, kNet);
  record.OnLinkEvent(AttemptEnded("QmPeer", old), 1200, kNet);
  std::vector<PeerReachFacts::Tried> tried = record.Facts("QmPeer", kNet).dial_tried;
  ASSERT_EQ(tried.size(), 2u);
  EXPECT_EQ(tried[0].address, At(other, "QmPeer")) << "read as its IPv4 address";
  EXPECT_EQ(tried[0].at_ms, 1100);
  EXPECT_EQ(tried[1].address, At(old, "QmPeer"));
  EXPECT_EQ(tried[1].at_ms, 1200) << "its latest failure";

  for (uint8_t i = 0; i < PeerReachRecord::kMaxTried + 2; ++i) {
    record.OnLinkEvent(AttemptEnded("QmMany", adp::IpEndpoint::V4(203, 0, 113, i, 4001)), 1000 + i, kNet);
  }
  tried = record.Facts("QmMany", kNet).dial_tried;
  ASSERT_EQ(tried.size(), PeerReachRecord::kMaxTried);
  EXPECT_EQ(tried.front().at_ms, 1002) << "the oldest went";

  LinkEvent yielding = AttemptEnded("QmTarget", old);
  yielding.yielding = true;
  LinkEvent carried = AttemptEnded("QmFar", old);
  carried.path_kind = amp::LinkPathKind::Carrier;
  LinkEvent inbound = AttemptEnded("QmIn", old);
  inbound.outbound = false;
  LinkEvent nowhere = AttemptEnded("QmNowhere", old);
  nowhere.remote.reset();
  for (const LinkEvent& e : {yielding, carried, inbound, nowhere}) {
    record.OnLinkEvent(e, 1000, kNet);
    EXPECT_TRUE(record.Facts(e.dial_key, kNet).dial_tried.empty()) << e.dial_key;
  }
}

// Kept for this host's own dials, never a verdict: a dial that tried only an address nobody proved for the peer (a
// record naming another host's address) marks nobody Down, whatever the attempt met there.
TEST(PeerReachRecordTest, AnUnprovenAddressTriedMarksNobodyDown) {
  PeerReachRecord record;
  const adp::IpEndpoint elsewhere = adp::IpEndpoint::V4(192, 0, 2, 7, 443);
  for (const LinkDropReason reason : {LinkDropReason::HandshakeTimeout, LinkDropReason::TransportFailed}) {
    const amp::LinkHandle handle{amp::LinkId{7}, 1};
    LinkEvent failed = Unanswered("QmPeer", reason);
    failed.proved_addresses_tried.clear();
    failed.heard_outside = true;
    failed.handle = handle;
    record.OnLinkEvent(failed, 1000, kNet);
    LinkEvent attempt = AttemptEnded("QmPeer", elsewhere, handle);
    attempt.reason = reason;
    record.OnLinkEvent(attempt, 1001, kNet);
    const PeerReachFacts f = record.Facts("QmPeer", kNet);
    EXPECT_NE(f.state, PeerReachState::Down) << LinkDropReasonName(reason);
    EXPECT_EQ(f.fails_in_row, 0);
    EXPECT_TRUE(f.failed_at.empty());
    ASSERT_EQ(f.dial_tried.size(), 1u) << "kept as this host's own dial";
    EXPECT_EQ(f.dial_tried[0].address, At(elsewhere, "QmPeer"));
  }
  EXPECT_EQ(record.Stats().failures_taken, 0u);
}

// A failed dial closes when its last attempt is told (Amp drops it after the DialFailed): the Dropped of the
// DialFailed's own link, not another's. One that is not told is waited for kDialCloseWaitMs at most. A
// yielding dial or one that lost a dual dial never closes: nothing waits for it.
TEST(PeerReachRecordTest, AFailedDialIsClosingUntilItsLastAttemptIsTold) {
  PeerReachRecord record;
  const adp::IpEndpoint old = adp::IpEndpoint::V4(198, 51, 100, 2, 4001);
  const amp::LinkHandle last{amp::LinkId{3}, 1};
  LinkEvent failed = Unanswered("QmPeer");
  failed.handle = last;
  EXPECT_FALSE(record.DialClosing("QmPeer", 1000)) << "no dial";
  record.OnLinkEvent(failed, 1000, kNet);
  EXPECT_TRUE(record.DialClosing("QmPeer", 1000));
  record.OnLinkEvent(AttemptEnded("QmPeer", old, amp::LinkHandle{amp::LinkId{2}, 1}), 1001, kNet);
  EXPECT_TRUE(record.DialClosing("QmPeer", 1001)) << "an earlier attempt's";
  EXPECT_FALSE(record.DialClosing("QmPeer", 1000 + PeerReachRecord::kDialCloseWaitMs)) << "not waited for longer";
  record.OnLinkEvent(AttemptEnded("QmPeer", adp::IpEndpoint::V4(198, 51, 100, 3, 4001), last), 1002, kNet);
  EXPECT_FALSE(record.DialClosing("QmPeer", 1002)) << "its last attempt, told";
  const PeerReachFacts facts = record.Facts("QmPeer", kNet);
  ASSERT_EQ(facts.dial_tried.size(), 2u);
  EXPECT_EQ(facts.dial_tried[0].at_ms, 1001) << "an earlier attempt: when it was told";
  EXPECT_EQ(facts.dial_tried[1].at_ms, 1000) << "the last attempt: when its dial failed, not when it was told";

  LinkEvent yielding = Unanswered("QmTarget");
  yielding.yielding = true;
  yielding.handle = last;
  record.OnLinkEvent(yielding, 1000, kNet);
  EXPECT_FALSE(record.DialClosing("QmTarget", 1000));
  LinkEvent lost = DialFailed("QmRace", LinkDropReason::DualDialLost);
  lost.handle = last;
  record.OnLinkEvent(lost, 1000, kNet);
  EXPECT_FALSE(record.DialClosing("QmRace", 1000));
}

// A failed dial's last attempt is its DialFailed's own link: the record knows it by that handle alone, and keeps it for
// the peer the DialFailed named, whatever the attempt's dial key (an alias) or the identity that answered it there, and
// says whose dial it closed. An earlier attempt is kept only under a dial key that is a PeerId.
TEST(PeerReachRecordTest, AFailedDialsLastAttemptIsKnownByItsHandleWhateverAnsweredIt) {
  PeerReachRecord record;
  const adp::IpEndpoint old = adp::IpEndpoint::V4(198, 51, 100, 2, 4001);
  const amp::LinkHandle last{amp::LinkId{3}, 1};

  // The old address answers as another identity.
  LinkEvent failed = Unanswered("QmPeer");
  failed.handle = last;
  EXPECT_FALSE(record.OnLinkEvent(failed, 1000, kNet).has_value()) << "a DialFailed closes nothing";
  LinkEvent other = AttemptEnded("QmPeer", old, last);
  other.peer_id = "QmOther";
  other.reason = LinkDropReason::HandshakeFailed;
  EXPECT_EQ(record.OnLinkEvent(other, 1002, kNet), std::optional<std::string>("QmPeer"));
  EXPECT_FALSE(record.DialClosing("QmPeer", 1002));
  ASSERT_EQ(record.Facts("QmPeer", kNet).dial_tried.size(), 1u);
  EXPECT_EQ(record.Facts("QmPeer", kNet).dial_tried[0].address, At(old, "QmPeer"));
  EXPECT_TRUE(record.Facts("QmOther", kNet).dial_tried.empty()) << "nothing for the identity that answered";

  // A dial under an alias key: its DialFailed names the peer (the book's PeerId), its attempts carry the alias.
  const std::string alias = "adp:198.51.100.9:4001";
  const amp::LinkHandle aliased{amp::LinkId{5}, 1};
  record.OnLinkEvent(AttemptEnded(alias, old, amp::LinkHandle{amp::LinkId{4}, 1}), 1010, kNet);
  LinkEvent alias_failed = Unanswered(alias);
  alias_failed.peer_id = "QmAliased";
  alias_failed.handle = aliased;
  record.OnLinkEvent(alias_failed, 1020, kNet);
  EXPECT_TRUE(record.DialClosing("QmAliased", 1020));
  EXPECT_EQ(record.OnLinkEvent(AttemptEnded(alias, old, aliased), 1021, kNet), std::optional<std::string>("QmAliased"));
  EXPECT_FALSE(record.DialClosing("QmAliased", 1021)) << "closed by its handle";
  const PeerReachFacts aliased_facts = record.Facts("QmAliased", kNet);
  ASSERT_EQ(aliased_facts.dial_tried.size(), 1u) << "the last attempt; the earlier one names no peer";
  EXPECT_EQ(aliased_facts.dial_tried[0].at_ms, 1020);
  EXPECT_TRUE(record.Facts(alias, kNet).dial_tried.empty());

  EXPECT_FALSE(record.OnLinkEvent(AttemptEnded("QmPeer", old, last), 1030, kNet).has_value()) << "closed already";
}

// An attempt this side ended (a dial given up or displaced, a drop asked for, a shutdown, room made, a dual dial lost)
// failed at nothing, and is not kept; if it is a failed dial's last, the dial still closes with it.
TEST(PeerReachRecordTest, AnAttemptThisSideEndedIsNotKeptAsTried) {
  PeerReachRecord record;
  const adp::IpEndpoint old = adp::IpEndpoint::V4(198, 51, 100, 2, 4001);
  for (const LinkDropReason reason :
       {LinkDropReason::DialAborted, LinkDropReason::Displaced, LinkDropReason::Requested,
        LinkDropReason::LocalShutdown, LinkDropReason::Yielded, LinkDropReason::DualDialLost}) {
    LinkEvent ended = AttemptEnded("QmPeer", old);
    ended.reason = reason;
    record.OnLinkEvent(ended, 1000, kNet);
    EXPECT_TRUE(record.Facts("QmPeer", kNet).dial_tried.empty()) << static_cast<int>(reason);
  }
  const amp::LinkHandle last{amp::LinkId{3}, 1};
  LinkEvent failed = Unanswered("QmPeer");
  failed.handle = last;
  record.OnLinkEvent(failed, 1100, kNet);
  LinkEvent aborted = AttemptEnded("QmPeer", old, last);
  aborted.reason = LinkDropReason::Requested;
  EXPECT_EQ(record.OnLinkEvent(aborted, 1101, kNet), std::optional<std::string>("QmPeer"));
  EXPECT_FALSE(record.DialClosing("QmPeer", 1101));
  EXPECT_TRUE(record.Facts("QmPeer", kNet).dial_tried.empty());

  LinkEvent timed_out = AttemptEnded("QmPeer", old);
  record.OnLinkEvent(timed_out, 1200, kNet);
  EXPECT_EQ(record.Facts("QmPeer", kNet).dial_tried.size(), 1u) << "one the far end or the network ended is kept";
}

// A second dial of the peer that fails while the first is closing takes the closing: the first's last attempt is then
// kept at the time it is told (the closing it ends is the second's), and the second's at its DialFailed.
TEST(PeerReachRecordTest, ASecondFailedDialTakesTheClosing) {
  PeerReachRecord record;
  const adp::IpEndpoint one = adp::IpEndpoint::V4(198, 51, 100, 2, 4001);
  const adp::IpEndpoint two = adp::IpEndpoint::V4(198, 51, 100, 3, 4001);
  const amp::LinkHandle first{amp::LinkId{3}, 1};
  const amp::LinkHandle second{amp::LinkId{4}, 1};
  LinkEvent failed = Unanswered("QmPeer");
  failed.handle = first;
  record.OnLinkEvent(failed, 1000, kNet);
  failed.handle = second;
  record.OnLinkEvent(failed, 1005, kNet);
  EXPECT_FALSE(record.OnLinkEvent(AttemptEnded("QmPeer", one, first), 1006, kNet).has_value());
  EXPECT_TRUE(record.DialClosing("QmPeer", 1006)) << "the second's still";
  EXPECT_EQ(record.OnLinkEvent(AttemptEnded("QmPeer", two, second), 1007, kNet), std::optional<std::string>("QmPeer"));
  const PeerReachFacts facts = record.Facts("QmPeer", kNet);
  ASSERT_EQ(facts.dial_tried.size(), 2u);
  EXPECT_EQ(facts.dial_tried[0].address, At(one, "QmPeer"));
  EXPECT_EQ(facts.dial_tried[0].at_ms, 1006) << "the first's last attempt: when it was told";
  EXPECT_EQ(facts.dial_tried[1].address, At(two, "QmPeer"));
  EXPECT_EQ(facts.dial_tried[1].at_ms, 1005) << "the second's: when its dial failed";
}

// Any Connected clears what the dials tried, and it belongs to the network it was tried on.
TEST(PeerReachRecordTest, AConnectOrANetworkChangeClearsWhatTheDialsTried) {
  PeerReachRecord record;
  const adp::IpEndpoint old = adp::IpEndpoint::V4(198, 51, 100, 2, 4001);
  record.OnLinkEvent(AttemptEnded("QmPeer", old), 1000, kNet);
  EXPECT_TRUE(record.Facts("QmPeer", kNet + 1).dial_tried.empty()) << "tried on the old network";
  ASSERT_EQ(record.Facts("QmPeer", kNet).dial_tried.size(), 1u);
  record.OnLinkEvent(AttemptEnded("QmPeer", old), 1100, kNet + 1);
  EXPECT_EQ(record.Facts("QmPeer", kNet + 1).dial_tried.size(), 1u) << "the new network's alone";
  EXPECT_TRUE(record.Facts("QmPeer", kNet).dial_tried.empty());
  record.OnLinkEvent(Connected("QmPeer"), 2000, kNet + 1);
  EXPECT_TRUE(record.Facts("QmPeer", kNet + 1).dial_tried.empty());
}

} // namespace
} // namespace pp::mesh
