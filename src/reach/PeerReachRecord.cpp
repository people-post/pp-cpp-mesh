#include "mesh/reach/PeerReachRecord.h"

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

/** The peer's Close refused the association: its link table was full, or its admission policy said no. */
bool RefusedByItsClose(const pp::amp::LinkEvent& event) {
  return event.peer_close_reason == pp::adp::CloseReason::TableFull ||
         event.peer_close_reason == pp::adp::CloseReason::Admission;
}

/**
 * The dial's last attempt ended on an answer from the address it went to, not on silence or an error of this host's:
 * another version (its version reply, hello or Close), a handshake that failed (its Close, its hello, another
 * identity), or a Close giving a reason. An empty Close (a v6.0.0 peer's) reads as a transport failure, as an
 * unreachable network does: taken for silence.
 */
bool AnAnswer(const pp::amp::LinkEvent& event) {
  return event.reason == pp::amp::LinkDropReason::VersionMismatch ||
         event.reason == pp::amp::LinkDropReason::HandshakeFailed ||
         event.peer_close_reason != pp::adp::CloseReason::Unspecified;
}

PeerReachFailure FailureOfDial(const pp::amp::LinkEvent& event) {
  switch (event.reason) {
    case pp::amp::LinkDropReason::HandshakeFailed:
      return PeerReachFailure::Refused;
    case pp::amp::LinkDropReason::TransportFailed:
      // A full table or an admission refusal comes as a transport failure; its Close says which.
      return RefusedByItsClose(event) ? PeerReachFailure::Refused : PeerReachFailure::Unreachable;
    case pp::amp::LinkDropReason::DualDialLost:
      return PeerReachFailure::None; // the peer answered on the other dial
    case pp::amp::LinkDropReason::VersionMismatch:
      return PeerReachFailure::VersionMismatch;
    default:
      return PeerReachFailure::NoAnswer;
  }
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
}

void PeerReachRecord::NoteFailed(const std::string& peer_id, const PeerReachFailure failure, const int64_t now_ms,
                                 const uint64_t network_gen, std::vector<std::string> failed_at) {
  if (peer_id.empty() || failure == PeerReachFailure::None) {
    return;
  }
  std::lock_guard lock(mu_);
  ++stats_.failures_taken;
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

void PeerReachRecord::OnLinkEvent(const pp::amp::LinkEvent& event, const int64_t now_ms, const uint64_t network_gen) {
  switch (event.kind) {
    case pp::amp::LinkEvent::Kind::Connected:
      NoteConnected(event.peer_id, PathOf(event.path_kind), now_ms);
      return;
    case pp::amp::LinkEvent::Kind::DialFailed: {
      if (event.yielding) {
        return; // work done for others (a helped walk): its short dial and its target say nothing the host acts on
      }
      const std::string peer = FailedPeer(event);
      const PeerReachFailure failure = FailureOfDial(event);
      if (peer.empty() || failure == PeerReachFailure::None || !Says(event)) {
        return;
      }
      NoteFailed(peer, failure, now_ms, network_gen, event.proved_addresses_tried);
      return;
    }
    case pp::amp::LinkEvent::Kind::Dropped: {
      if (!event.was_connected || event.yielding) {
        return;
      }
      const PeerReachFailure failure = LossFailure(event);
      if (event.peer_id.empty() || failure == PeerReachFailure::None || !Says(event)) {
        return;
      }
      NoteFailed(event.peer_id, failure, now_ms, network_gen, LostAt(event));
      return;
    }
    case pp::amp::LinkEvent::Kind::PathChanged:
      return;
  }
}

bool PeerReachRecord::Says(const pp::amp::LinkEvent& event) {
  // A dial at addresses nobody proved for the peer may have gone to the wrong host: it says nothing of the peer.
  if (event.kind == pp::amp::LinkEvent::Kind::DialFailed && event.proved_addresses_tried.empty()) {
    std::lock_guard lock(mu_);
    ++stats_.failures_not_taken_unproven;
    return false;
  }
  // A carried link's loss says nothing of the peer: the carrier, or its link, may be what went.
  if (event.path_kind == pp::amp::LinkPathKind::Carrier) {
    std::lock_guard lock(mu_);
    ++stats_.failures_not_taken_carried;
    return false;
  }
  // A dial the address answered (a refusal, another version) proves the network worked: the answer is taken.
  if (event.kind == pp::amp::LinkEvent::Kind::DialFailed && AnAnswer(event)) {
    return true;
  }
  // Silence, or an error of this host's, while it heard nobody outside its own networks: its own way out may be what
  // failed.
  if (!event.heard_outside) {
    std::lock_guard lock(mu_);
    ++stats_.failures_not_taken_nobody_heard;
    return false;
  }
  return true;
}

PeerReachFacts PeerReachRecord::AsOf(const Entry& entry, const uint64_t network_gen) {
  PeerReachFacts f = entry.facts;
  if (f.state == PeerReachState::Down && entry.down_network_gen != network_gen) {
    f.state = PeerReachState::Unknown; // judged on another network
    f.retry_at_ms = 0;
  }
  return f;
}

PeerReachFacts PeerReachRecord::Facts(const std::string& peer_id, const uint64_t network_gen) const {
  std::lock_guard lock(mu_);
  auto it = entries_.find(peer_id);
  return it == entries_.end() ? PeerReachFacts{} : AsOf(it->second, network_gen);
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
