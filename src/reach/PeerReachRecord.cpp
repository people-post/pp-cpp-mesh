#include "mesh/reach/PeerReachRecord.h"

#include "mesh/reach/DialCut.h"

#include "amp/link/AdpMultiaddr.h"

#include <algorithm>
#include <chrono>

namespace pp::mesh {
namespace {

PeerLinkKind PathOf(const pp::amp::LinkPathKind kind) {
  switch (kind) {
    case pp::amp::LinkPathKind::Direct:
      return PeerLinkKind::Direct;
    case pp::amp::LinkPathKind::Punched:
      return PeerLinkKind::Punched;
    case pp::amp::LinkPathKind::Carrier:
      return PeerLinkKind::Relayed;
  }
  return PeerLinkKind::Unknown;
}

/** A failed dial names its peer by the dial book's PeerId, else by a dial key that is one (aliases carry a scheme). */
std::string FailedPeer(const pp::amp::LinkEvent& event) {
  if (!event.peer_id.empty()) {
    return event.peer_id;
  }
  return event.dial_key.find(':') == std::string::npos ? event.dial_key : std::string();
}

/** A link this side ended: a dial given up or displaced, a drop asked for, a shutdown, room made, a dual dial lost. */
bool EndedHere(const pp::amp::LinkDropReason reason) {
  using R = pp::amp::LinkDropReason;
  return reason == R::DialAborted || reason == R::Displaced || reason == R::Requested || reason == R::LocalShutdown ||
         reason == R::Yielded || reason == R::DualDialLost;
}

/**
 * The peer's word from an address proved for it, and the hold it sets (docs/PEER_REACH.md § 4.2a): another version
 * holds until a node could have changed its version; every other answer is the short hold, the peer being there.
 */
PeerReachFailure FailureOfAnswer(const pp::amp::DialAnswer& answer) {
  switch (answer.kind) {
    case pp::amp::DialAnswerKind::VersionReply:
      return PeerReachFailure::VersionMismatch;
    case pp::amp::DialAnswerKind::Close:
      // A Close naming the MSH versions it speaks is a version matter; every other Close (a full table, an admission
      // refusal, a handshake failed on its side, a shutdown, no reason or one this release does not know) a refusal.
      return answer.peer_close_reason == pp::adp::CloseReason::UnsupportedMshVersion ? PeerReachFailure::VersionMismatch
                                                                                     : PeerReachFailure::Refused;
    case pp::amp::DialAnswerKind::HandshakeMessage:
    case pp::amp::DialAnswerKind::OtherIdentity:
      return PeerReachFailure::Refused;
  }
  return PeerReachFailure::Refused;
}

/**
 * A failed dial no proved address answered: silence, or an error of this host's. Its last attempt's reason names it
 * (whatever an unproven address said is not the peer's word); both hold as long.
 */
PeerReachFailure FailureOfSilence(const pp::amp::LinkEvent& event) {
  return event.reason == pp::amp::LinkDropReason::TransportFailed ? PeerReachFailure::Unreachable
                                                                  : PeerReachFailure::NoAnswer;
}

/** A connected link's drop that says the peer is gone; most drops (closed, idle, ours) say nothing. */
PeerReachFailure LossFailure(const pp::amp::LinkEvent& event) {
  if (event.reason == pp::amp::LinkDropReason::ConnectionDead && event.keepalive_interval_ms > 0) {
    return PeerReachFailure::KeepaliveLost;
  }
  if (event.reason == pp::amp::LinkDropReason::TransportFailed) {
    return PeerReachFailure::Unreachable;
  }
  if (event.reason == pp::amp::LinkDropReason::Unresponsive) {
    return PeerReachFailure::NoAnswer; // asked to prove it is alive, it did not answer
  }
  return PeerReachFailure::None;
}

/** A lost link's address, when this host dialled it (an inbound link's source is not where the peer listens). */
std::vector<std::string> LostAt(const pp::amp::LinkEvent& event) {
  if (!event.outbound || !event.remote || event.path_kind == pp::amp::LinkPathKind::Carrier) {
    return {};
  }
  auto formatted = pp::amp::FormatAdpMultiaddr(*event.remote, event.peer_id);
  return formatted ? std::vector<std::string>{std::move(formatted.value())} : std::vector<std::string>{};
}

} // namespace

const char* PeerReachStateName(const PeerReachState state) {
  switch (state) {
    case PeerReachState::Unknown:
      return "unknown";
    case PeerReachState::Live:
      return "live";
    case PeerReachState::Down:
      return "down";
  }
  return "unknown";
}

const char* PeerReachFailureName(const PeerReachFailure failure) {
  switch (failure) {
    case PeerReachFailure::None:
      return "none";
    case PeerReachFailure::NoAnswer:
      return "no-answer";
    case PeerReachFailure::Refused:
      return "refused";
    case PeerReachFailure::KeepaliveLost:
      return "keepalive-lost";
    case PeerReachFailure::Unreachable:
      return "unreachable";
    case PeerReachFailure::VersionMismatch:
      return "version-mismatch";
  }
  return "none";
}

int64_t PeerReachRecord::NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

PeerReachRecord::Entry& PeerReachRecord::Touch(const std::string& peer_id, const int64_t now_ms) {
  auto it = entries_.find(peer_id);
  if (it == entries_.end()) {
    if (entries_.size() >= kMaxPeers) {
      auto oldest = std::min_element(entries_.begin(), entries_.end(), [](const auto& a, const auto& b) {
        return a.second.touched_ms < b.second.touched_ms;
      });
      entries_.erase(oldest);
    }
    it = entries_.emplace(peer_id, Entry{}).first;
  }
  it->second.touched_ms = now_ms;
  return it->second;
}

PeerReachRecord::TriedEntry& PeerReachRecord::TouchTried(const std::string& peer_id, const int64_t now_ms) {
  auto it = tried_.find(peer_id);
  if (it == tried_.end()) {
    if (tried_.size() >= kMaxTriedPeers) {
      tried_.erase(std::min_element(tried_.begin(), tried_.end(), [](const auto& a, const auto& b) {
        return a.second.touched_ms < b.second.touched_ms;
      }));
    }
    it = tried_.emplace(peer_id, TriedEntry{}).first;
  }
  it->second.touched_ms = now_ms;
  return it->second;
}

void PeerReachRecord::NoteConnected(const std::string& peer_id, const PeerLinkKind path, const int64_t now_ms) {
  if (peer_id.empty()) {
    return;
  }
  std::lock_guard lock(mu_);
  PeerReachFacts& f = Touch(peer_id, now_ms).facts;
  f.state = PeerReachState::Live;
  f.last_ok_ms = now_ms;
  f.last_ok_path = path;
  f.down_since_ms = 0;
  f.retry_at_ms = 0;
  f.fails_in_row = 0;
  f.unanswered_at_ms = 0;
  f.dial_failed_at.clear();
  f.dial_failed_at_ms = 0;
  tried_.erase(peer_id);
}

void PeerReachRecord::NoteFailed(const std::string& peer_id, const PeerReachFailure failure, const int64_t now_ms,
                                 const uint64_t network_gen, std::vector<std::string> failed_at) {
  Take(peer_id, failure, now_ms, network_gen, std::move(failed_at), false);
}

void PeerReachRecord::Take(const std::string& peer_id, const PeerReachFailure failure, const int64_t now_ms,
                           const uint64_t network_gen, std::vector<std::string> failed_at, const bool answer) {
  if (peer_id.empty() || failure == PeerReachFailure::None) {
    return;
  }
  std::lock_guard lock(mu_);
  ++stats_.failures_taken;
  if (answer) {
    ++stats_.failures_taken_answers;
  }
  Entry& entry = Touch(peer_id, now_ms);
  PeerReachFacts& f = entry.facts;
  if (f.state != PeerReachState::Down || entry.down_network_gen != network_gen) {
    f.down_since_ms = now_ms;
    f.fails_in_row = 0;
  }
  ++f.fails_in_row;
  f.state = PeerReachState::Down;
  f.last_fail_ms = now_ms;
  f.last_failure = failure;
  f.failed_at = std::move(failed_at);
  entry.down_network_gen = network_gen;
  if (failure == PeerReachFailure::Refused) {
    f.retry_at_ms = now_ms + kRetryRefusedMs;
  } else if (failure == PeerReachFailure::VersionMismatch) {
    f.retry_at_ms = now_ms + kRetryMaxMs; // a node does not change its version in minutes
  } else {
    const int doublings = std::min(f.fails_in_row - 1, 3);
    f.retry_at_ms = now_ms + std::min(kRetryFirstMs << doublings, kRetryMaxMs);
  }
}

std::optional<std::string> PeerReachRecord::OnLinkEvent(const pp::amp::LinkEvent& event, const int64_t now_ms,
                                                        const uint64_t network_gen) {
  switch (event.kind) {
    case pp::amp::LinkEvent::Kind::Connected:
      NoteConnected(event.peer_id, PathOf(event.path_kind), now_ms);
      return std::nullopt;
    case pp::amp::LinkEvent::Kind::DialFailed: {
      if (event.yielding || event.reason == pp::amp::LinkDropReason::DualDialLost) {
        // A yielding dial is work done for others (a helped walk): its short dial and its target say nothing the host
        // acts on. A dial that lost a dual dial: the peer answered on the other one.
        return std::nullopt;
      }
      const std::string peer = FailedPeer(event);
      if (peer.empty()) {
        return std::nullopt;
      }
      if (event.handle.valid()) {
        // Its last attempt's Dropped comes after this (DialClosing): the Dropped of this handle.
        std::lock_guard lock(mu_);
        TriedEntry& tried = TouchTried(peer, now_ms);
        tried.closing = event.handle;
        tried.closing_since_ms = now_ms;
      }
      if (event.proved_answer) {
        // The peer's word from an address proved for it: the network worked, and the answer is taken at that address.
        NoteDialFailedAt(peer, event.proved_addresses_tried, now_ms, network_gen);
        Take(peer, FailureOfAnswer(*event.proved_answer), now_ms, network_gen, {event.proved_answer->address}, true);
        return std::nullopt;
      }
      const NotTaken not_taken = Says(event);
      if (not_taken == NotTaken::None || not_taken == NotTaken::NobodyHeard) {
        NoteDialFailedAt(peer, event.proved_addresses_tried, now_ms, network_gen);
      }
      if (not_taken == NotTaken::NobodyHeard) {
        // Exactly a dial that would have been taken had someone outside been heard: kept as a fact, not a verdict.
        NoteUnanswered(peer, now_ms, network_gen);
      }
      if (not_taken != NotTaken::None) {
        return std::nullopt;
      }
      NoteFailed(peer, FailureOfSilence(event), now_ms, network_gen, event.proved_addresses_tried);
      return std::nullopt;
    }
    case pp::amp::LinkEvent::Kind::Dropped: {
      if (!event.was_connected) {
        return NoteAttemptFailed(event, now_ms, network_gen);
      }
      if (event.yielding) {
        return std::nullopt;
      }
      const PeerReachFailure failure = LossFailure(event);
      if (event.peer_id.empty() || failure == PeerReachFailure::None || Says(event) != NotTaken::None) {
        return std::nullopt;
      }
      NoteFailed(event.peer_id, failure, now_ms, network_gen, LostAt(event));
      return std::nullopt;
    }
    case pp::amp::LinkEvent::Kind::PathChanged:
      return std::nullopt;
  }
  return std::nullopt;
}

std::optional<std::string> PeerReachRecord::NoteAttemptFailed(const pp::amp::LinkEvent& event, const int64_t now_ms,
                                                              const uint64_t network_gen) {
  std::lock_guard lock(mu_);
  // The dial's last attempt, by its handle alone (the DialFailed's own link): its peer is the one the DialFailed named,
  // whatever the attempt's dial key (an alias) or the identity that answered it.
  std::string peer;
  if (event.handle.valid()) {
    const auto closed = std::find_if(tried_.begin(), tried_.end(),
                                     [&event](const auto& t) { return t.second.closing == event.handle; });
    if (closed != tried_.end()) {
      peer = closed->first;
    }
  }
  const bool closes = !peer.empty();
  if (!closes) {
    // An earlier attempt: the peer the dial was for is its dial key when that is a PeerId. An attempt's own PeerId may
    // be another identity's, and an alias key names no peer the record can tell: neither is kept.
    if (event.dial_key.empty() || event.dial_key.find(':') != std::string::npos) {
      return std::nullopt;
    }
    peer = event.dial_key;
  }
  // An attempt of this host's own direct dial that reached an address and that the far end or the network ended (a
  // yielding one is work done for others; one this side ended, as a dial given up, failed at nothing).
  const bool tried = event.outbound && !event.yielding && event.remote &&
                     event.path_kind != pp::amp::LinkPathKind::Carrier && !EndedHere(event.reason);
  if (!tried && !closes) {
    return std::nullopt;
  }
  TriedEntry& entry = TouchTried(peer, now_ms);
  // The last attempt is tried when its dial failed, however late it is told: a reach that started after the
  // DialFailed tried nothing there.
  const int64_t tried_at_ms = closes ? entry.closing_since_ms : now_ms;
  if (closes) {
    entry.closing.reset();
  }
  std::optional<std::string> closed;
  if (closes) {
    closed = peer;
  }
  if (!tried) {
    return closed;
  }
  auto address = pp::amp::FormatAdpMultiaddr(Unmapped(*event.remote), peer);
  if (!address) {
    return closed;
  }
  if (entry.network_gen != network_gen) {
    entry.list.clear(); // tried on another network
    entry.network_gen = network_gen;
  }
  std::erase_if(entry.list, [&](const PeerReachFacts::Tried& t) { return t.address == address.value(); });
  if (entry.list.size() >= kMaxTried) {
    entry.list.erase(entry.list.begin()); // the oldest
  }
  entry.list.push_back({std::move(address.value()), tried_at_ms});
  return closed;
}

bool PeerReachRecord::DialClosing(const std::string& peer_id, const int64_t now_ms) const {
  std::lock_guard lock(mu_);
  auto it = tried_.find(peer_id);
  return it != tried_.end() && it->second.closing && now_ms - it->second.closing_since_ms < kDialCloseWaitMs;
}

void PeerReachRecord::NoteUnanswered(const std::string& peer_id, const int64_t now_ms, const uint64_t network_gen) {
  std::lock_guard lock(mu_);
  Entry& entry = Touch(peer_id, now_ms);
  entry.facts.unanswered_at_ms = now_ms;
  entry.unanswered_network_gen = network_gen;
}

void PeerReachRecord::NoteDialFailedAt(const std::string& peer_id, std::vector<std::string> tried, const int64_t now_ms,
                                       const uint64_t network_gen) {
  std::lock_guard lock(mu_);
  Entry& entry = Touch(peer_id, now_ms);
  entry.facts.dial_failed_at = std::move(tried);
  entry.facts.dial_failed_at_ms = now_ms;
  entry.dial_failed_network_gen = network_gen;
}

PeerReachRecord::NotTaken PeerReachRecord::Says(const pp::amp::LinkEvent& event) {
  // A dial at addresses nobody proved for the peer may have gone to the wrong host: it says nothing of the peer.
  if (event.kind == pp::amp::LinkEvent::Kind::DialFailed && event.proved_addresses_tried.empty()) {
    std::lock_guard lock(mu_);
    ++stats_.failures_not_taken_unproven;
    return NotTaken::Unproven;
  }
  // A carried link's loss says nothing of the peer: the carrier, or its link, may be what went.
  if (event.path_kind == pp::amp::LinkPathKind::Carrier) {
    std::lock_guard lock(mu_);
    ++stats_.failures_not_taken_carried;
    return NotTaken::Carried;
  }
  // Silence, or an error of this host's, while it heard nobody outside its own networks: its own way out may be what
  // failed.
  if (!event.heard_outside) {
    std::lock_guard lock(mu_);
    ++stats_.failures_not_taken_nobody_heard;
    return NotTaken::NobodyHeard;
  }
  return NotTaken::None;
}

PeerReachFacts PeerReachRecord::AsOf(const Entry& entry, const uint64_t network_gen) {
  PeerReachFacts f = entry.facts;
  if (f.state == PeerReachState::Down && entry.down_network_gen != network_gen) {
    f.state = PeerReachState::Unknown; // judged on another network
    f.retry_at_ms = 0;
  }
  if (entry.unanswered_network_gen != network_gen) {
    f.unanswered_at_ms = 0; // set on another network
  }
  if (entry.dial_failed_network_gen != network_gen) {
    f.dial_failed_at.clear(); // set on another network
    f.dial_failed_at_ms = 0;
  }
  return f;
}

PeerReachFacts PeerReachRecord::Facts(const std::string& peer_id, const uint64_t network_gen) const {
  std::lock_guard lock(mu_);
  auto it = entries_.find(peer_id);
  PeerReachFacts f = it == entries_.end() ? PeerReachFacts{} : AsOf(it->second, network_gen);
  if (const auto tried = tried_.find(peer_id); tried != tried_.end() && tried->second.network_gen == network_gen) {
    f.dial_tried = tried->second.list; // else tried on another network
  }
  return f;
}

bool PeerReachRecord::MayDial(const std::string& peer_id, const int64_t now_ms, const uint64_t network_gen) const {
  const PeerReachFacts f = Facts(peer_id, network_gen);
  return f.state != PeerReachState::Down || now_ms >= f.retry_at_ms;
}

size_t PeerReachRecord::Size() const {
  std::lock_guard lock(mu_);
  return entries_.size();
}

PeerReachRecordStats PeerReachRecord::Stats() const {
  std::lock_guard lock(mu_);
  return stats_;
}

} // namespace pp::mesh
