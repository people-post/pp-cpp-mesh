#include "mesh/live/LivePathLogic.h"

namespace pp::mesh {

LiveChannelCloseAction RouteLiveChannelClose(const LiveChannelCloseInput& in) {
  if (in.placeholder) {
    return LiveChannelCloseAction::DropPlaceholder;
  }
  switch (in.slot) {
    case LivePathSlot::Candidate:
      return LiveChannelCloseAction::AbandonCandidate;
    case LivePathSlot::Retiring:
      return LiveChannelCloseAction::DropRetiring;
    case LivePathSlot::Standby:
      return LiveChannelCloseAction::DropStandby;
    case LivePathSlot::Active:
      break;
  }
  // K014: whoever closed it — the peer's hang-up comes as its caller's `bye` first (the set is gone by its close).
  if (in.ready) {
    return LiveChannelCloseAction::ActivePathClosed;
  }
  return in.remote_terminal ? LiveChannelCloseAction::TearDownByPeer : LiveChannelCloseAction::TearDown;
}

LiveActiveCloseAction DecideLiveActiveClose(const LiveActiveCloseInput& in) {
  if (in.media && in.remote_close && in.control_open) {
    return LiveActiveCloseAction::AwaitControl;
  }
  if (in.retiring_alive) {
    return LiveActiveCloseAction::FallBackToRetiring;
  }
  if (in.standby_alive) {
    return LiveActiveCloseAction::FailOverToStandby;
  }
  return LiveActiveCloseAction::PathLost;
}

bool ShouldFailOverToStandby(const LiveFailoverInput& in) {
  if (!in.have_standby || !in.standby_link_alive) {
    return false;
  }
  if (in.peer_heartbeats && in.standby_silence_ms >= kLivePathStandbyStaleMs) {
    return false;
  }
  if (in.active_link_lost) {
    return true;
  }
  return !in.awaiting_bye && in.peer_heartbeats && in.active_silence_ms >= kLivePathActiveSilenceFailoverMs &&
         in.since_failover_ms >= kLivePathFailoverHoldDownMs;
}

bool ShouldEnterPathLost(const LiveFailoverInput& in) {
  if (ShouldFailOverToStandby(in)) {
    return false;
  }
  if (in.active_link_lost) {
    return true;
  }
  return !in.awaiting_bye && in.peer_heartbeats && in.active_silence_ms >= kLivePathActiveSilenceLostMs &&
         in.since_failover_ms >= kLivePathFailoverHoldDownMs;
}

bool LiveSeqWindow::Accept(const uint32_t seq) {
  const auto anchor = [&]() {
    have_ = true;
    highest_ = seq;
    seen_.reset();
    seen_.set(0);
    return true;
  };
  if (!have_) {
    return anchor();
  }
  if (seq > highest_) {
    const uint32_t shift = seq - highest_;
    if (shift >= kWindow) {
      seen_.reset();
    } else {
      seen_ <<= shift;
    }
    seen_.set(0);
    highest_ = seq;
    return true;
  }
  const uint32_t behind = highest_ - seq;
  if (behind >= kWindow) {
    return anchor(); // far behind: the sender restarted its seq
  }
  if (seen_.test(behind)) {
    return false;
  }
  seen_.set(behind);
  return true;
}

LiveRetiringAction DecideLiveRetiring(const LiveRetiringInput& in) {
  if (in.link_lost || in.since_switch_ms >= kLivePathRetireAbandonMs) {
    return LiveRetiringAction::Drop;
  }
  if (in.drove_switch && !in.release_sent && in.can_send && in.since_switch_ms >= kLivePathRetireAfterSwitchMs &&
      (in.rx_since_switch || in.since_switch_ms >= kLivePathRetireAtMostMs)) {
    return LiveRetiringAction::SendRelease;
  }
  return LiveRetiringAction::Keep;
}

bool LocalWinsLivePathGlare(const bool local_offerer, const bool remote_offerer, const std::string& local_peer_id,
                            const std::string& remote_peer_id) {
  if (local_offerer != remote_offerer) {
    return local_offerer;
  }
  if (local_peer_id.empty() || remote_peer_id.empty()) {
    return false; // claiming a win without both identities makes both ends refuse
  }
  return local_peer_id > remote_peer_id;
}

} // namespace pp::mesh
