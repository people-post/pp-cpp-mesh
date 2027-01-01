#include "mesh/reachability/punch/client/PunchClientCoordinator.h"

#include "mesh/reachability/punch/PunchBurst.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/AdpMultiaddr.h"
#include "mesh/reachability/punch/PunchLogic.h"
#include "common/SettledWait.h"
#include "common/ValueJson.h"
#include "mesh/shared/AmpChannelOpen.h"
#include "mesh/shared/JobBookings.h"

#include <atomic>
#include <chrono>
#include <memory>
namespace pp::mesh {
namespace {

using Clock = std::chrono::steady_clock;

std::vector<uint8_t> JsonToBody(const std::string& json_utf8) {
  return {json_utf8.begin(), json_utf8.end()};
}

PunchFailure OutsideAudience() {
  return PunchFailure::Of(PunchErr::OutsideAudience,
                          "punch: the target is outside the direct-connections audience (relay only)");
}

} // namespace

PunchClientCoordinator::PunchClientCoordinator(pp::amp::AmpRuntime& runtime) : runtime_(runtime) {}

void PunchClientCoordinator::TryColdPunchAsync(const std::string& introducer_peer_key,
                                               const std::string& target_peer_id,
                                               const std::vector<std::string>& my_addrs,
                                               std::function<void(PunchRoe)> on_done, int window_ms,
                                               const PeerReachRole role) {
  RunPunchAsync(introducer_peer_key, target_peer_id, my_addrs, window_ms, "cold", std::move(on_done), role);
}

void PunchClientCoordinator::TryUpgradePunchAsync(const std::string& introducer_peer_key,
                                                  const std::string& target_peer_id,
                                                  const std::vector<std::string>& my_addrs,
                                                  std::function<void(PunchRoe)> on_done, int window_ms) {
  RunPunchAsync(introducer_peer_key, target_peer_id, my_addrs, window_ms, "upgrade", std::move(on_done));
}

void PunchClientCoordinator::TrySignalingPunchBurstAsync(const std::vector<std::string>& peer_addrs,
                                                         std::function<void(PunchRoe)> on_done, int window_ms) {
  if (!on_done) {
    return;
  }
  if (!IsStarted()) {
    on_done(PunchRoe::error(Failure::Of(Err::NotStarted, "punch: not started")));
    return;
  }
  const auto sanitized = DialablePunchAddrs(peer_addrs);
  if (sanitized.empty()) {
    on_done(PunchRoe::error(Failure::Of(Err::InvalidRequest, "punch: no peer candidates")));
    return;
  }
  if (disclosure_.load(std::memory_order_acquire)) {
    for (const std::string& ma : sanitized) {
      const auto parsed = pp::amp::ParseAdpMultiaddr(ma);
      if (!parsed || parsed->peer_id.empty() || !AllowsTarget(parsed->peer_id)) {
        // Under an audience a burst names its peer in each address: one it cannot name, or one outside the
        // audience, is not burst at.
        on_done(PunchRoe::error(OutsideAudience()));
        return;
      }
    }
  }
  // The burst's peer is the one its first address naming a peer names: that peer alone is booked, at the addresses
  // that name it (the peer's word, through signaling), and the book is put back when the burst ends without it
  // (docs/PEER_REACH.md § 4.2b).
  std::string remote_peer_id;
  std::vector<std::string> named_addrs;
  for (const std::string& ma : sanitized) {
    if (auto parsed = pp::amp::ParseAdpMultiaddr(ma); parsed && !parsed->peer_id.empty()) {
      if (remote_peer_id.empty()) {
        remote_peer_id = parsed->peer_id;
      }
      if (parsed->peer_id == remote_peer_id) {
        named_addrs.push_back(ma);
      }
    }
  }
  // Booked and started in one lane turn, as the sync's burst is: the caller may be on any thread, and waits for none.
  PostStrand([this, sanitized, named_addrs = std::move(named_addrs), remote_peer_id, window_ms,
              on_done = std::move(on_done)]() mutable {
    if (!IsStarted()) {
      on_done(PunchRoe::error(Failure::Of(Err::NotStarted, "punch: not started")));
      return;
    }
    const std::shared_ptr<JobBookings::Booking> booked =
        named_addrs.empty() ? nullptr : JobBookings::Of(runtime_)->Book(remote_peer_id, named_addrs);
    const int burst_window = window_ms > 0 ? window_ms : 2000;
    PrimeThenBurst(runtime_, sanitized, std::chrono::milliseconds(burst_window),
                   [this, on_done = std::move(on_done), remote_peer_id, booked](pp::amp::BurstDialResult r) mutable {
                     PunchBurstResult burst = ToPunchBurst(std::move(r));
                     PublishIfPunchConnected(runtime_, remote_peer_id, burst);
                     if (booked) {
                       booked->End(/*keep=*/burst.ok && !burst.dialed.empty()); // kept only where the link stands
                     }
                     PunchResult result;
                     result.epoch_id = "signaling";
                     result.ok = burst.ok;
                     result.winner_multiaddr = burst.dialed;
                     result.error = burst.ok ? "" : burst.error;
                     if (burst.ok) {
                       on_done(result);
                     } else {
                       on_done(PunchRoe::error(
                           Failure::Of(Err::PunchFailed, burst.error.empty() ? "punch burst failed" : burst.error)));
                     }
                   });
  });
}

PunchClientCoordinator::PunchRoe PunchClientCoordinator::TryColdPunch(const std::string& introducer_peer_key,
                                                                      const std::string& target_peer_id,
                                                                      const std::vector<std::string>& my_addrs,
                                                                      int window_ms) {
  return RunPunch(introducer_peer_key, target_peer_id, my_addrs, window_ms, "cold");
}

PunchClientCoordinator::PunchRoe PunchClientCoordinator::TryUpgradePunch(const std::string& introducer_peer_key,
                                                                         const std::string& target_peer_id,
                                                                         const std::vector<std::string>& my_addrs,
                                                                         int window_ms) {
  return RunPunch(introducer_peer_key, target_peer_id, my_addrs, window_ms, "upgrade");
}

PunchClientCoordinator::PunchRoe PunchClientCoordinator::RunPunch(const std::string& introducer_peer_key,
                                                                  const std::string& target_peer_id,
                                                                  const std::vector<std::string>& my_addrs,
                                                                  int window_ms, const std::string& reason) {
  SettledWait<PunchResult, Failure> wait;
  const int window = window_ms > 0 ? window_ms : 2000;
  const auto deadline = Clock::now() + std::chrono::milliseconds(window + 4000);
  RunPunchAsync(introducer_peer_key, target_peer_id, my_addrs, window_ms, reason,
                [wait](PunchRoe value) { wait.Finish(std::move(value)); });
  // Blocks this thread until the answer: the driver runs the lane meanwhile (never the lane's own thread).
  return wait.Wait(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()),
                   Failure::Of(Err::Timeout, "punch: cold punch timed out"));
}

void PunchClientCoordinator::RunPunchAsync(const std::string& introducer_peer_key, const std::string& target_peer_id,
                                           const std::vector<std::string>& my_addrs, int window_ms,
                                           const std::string& reason, std::function<void(PunchRoe)> on_done,
                                           const PeerReachRole role) {
  auto settled = std::make_shared<std::atomic<bool>>(false);
  auto finish_once = std::make_shared<std::function<void(PunchRoe)>>();
  *finish_once = [on_done = std::move(on_done), settled](PunchRoe value) {
    if (settled->exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    if (on_done) {
      on_done(std::move(value));
    }
  };

  if (!IsStarted()) {
    (*finish_once)(PunchRoe::error(Failure::Of(Err::NotStarted, "amp punch coordinator not started")));
    return;
  }
  if (target_peer_id.empty()) {
    (*finish_once)(PunchRoe::error(Failure::Of(Err::InvalidRequest, "empty target_peer_id")));
    return;
  }
  if (role == PeerReachRole::Peer && !AllowsTarget(target_peer_id)) {
    (*finish_once)(PunchRoe::error(OutsideAudience()));
    return;
  }
  if (!runtime_.GetLinkSnapshot(introducer_peer_key).has_endpoint) {
    (*finish_once)(PunchRoe::error(Failure::Of(Err::EndpointNotRegistered, "introducer endpoint not registered")));
    return;
  }
  const auto sanitized = SanitizePunchAddrs(my_addrs);
  if (sanitized.empty()) {
    (*finish_once)(PunchRoe::error(Failure::Of(Err::InvalidRequest, "no my_addrs")));
    return;
  }
  const int window = window_ms > 0 ? window_ms : 2000;
  const auto deadline = Clock::now() + std::chrono::milliseconds(window + 4000);

  PunchConnectRequest req;
  req.target_peer_id = target_peer_id;
  req.addrs = sanitized;
  req.window_ms = window;
  req.reason = reason.empty() ? "cold" : reason;
  const std::string request_json = EncodePunchConnect(req);

  // The introducer channel's session, once bound (BindChannel, when it opened); empty before.
  auto session_holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
  auto finish = std::make_shared<std::function<void(PunchRoe)>>();
  *finish = [this, finish_once, session_holder](PunchRoe value) {
    auto deliver = [finish_once, session_holder, value = std::move(value)]() mutable {
      if (const auto session = *session_holder) {
        session->Close();
      }
      (*finish_once)(std::move(value));
    };
    PostDeferred(std::move(deliver));
  };

  const auto read_timeout = PunchRemainingTimeout(deadline);
  runtime_.EnsureAssociation(introducer_peer_key, [this, introducer_peer_key, target_peer_id, request_json, finish,
                                                   session_holder, deadline, read_timeout,
                                                   settled](pp::amp::LinkRoe assoc) mutable {
    if (!assoc) {
      (*finish)(PunchRoe::error(WrapPunchLinkFailure(assoc.error())));
      return;
    }
    runtime_.OpenChannel(
        introducer_peer_key, kAmpPunchProtocolId, PunchJsonChannelPolicy(read_timeout),
        [this, introducer_peer_key, target_peer_id, request_json, finish, session_holder, deadline, read_timeout,
         settled](pp::amp::ChannelRoe channel) mutable {
          if (!channel) {
            (*finish)(PunchRoe::error(WrapPunchLinkFailure(channel.error())));
            return;
          }
          AmpAwaitChannelOpen(
              runtime_, introducer_peer_key, *channel, deadline,
              [this, introducer_peer_key, channel_id = *channel, target_peer_id, request_json, finish, session_holder,
               deadline, read_timeout, settled](const pp::amp::ChannelOpenRoe& opened) mutable {
                // Stopped while waiting: as a refused open (the poll this replaced checked it each turn).
                if (!opened || !IsStarted()) {
                  (*finish)(PunchRoe::error(Failure::Of(Err::ChannelFailed, "punch: introducer channel open failed")));
                  return;
                }
                const pp::amp::LinkHandle link = runtime_.SnapshotByDialKey(introducer_peer_key).handle;
                const auto state = runtime_.GetChannelState(link, channel_id);
                if (!state || *state != pp::amp::ChannelState::Open) {
                  (*finish)(PunchRoe::error(Failure::Of(Err::ChannelFailed, "punch: introducer channel open failed")));
                  return;
                }
                *session_holder = runtime_.BindChannel(
                    link, channel_id, PunchJsonChannelPolicy(read_timeout),
                    [this, finish, target_peer_id](Roe<std::vector<uint8_t>> frame) {
                      if (!frame) {
                        (*finish)(
                            PunchRoe::error(Failure::Of(Err::ChannelFailed, "punch: failed to read introducer frame")));
                        return false;
                      }
                      auto root = common::TryParseObject(std::string(frame->begin(), frame->end()));
                      if (!root) {
                        (*finish)(PunchRoe::error(Failure::Of(Err::ProtocolError, "punch: invalid introducer frame")));
                        return false;
                      }
                      const std::string op = PunchOp(*root).value_or("");
                      if (op == "result") {
                        auto result = DecodePunchResult(*root);
                        if (!result) {
                          (*finish)(PunchRoe::error(Failure::Of(Err::ProtocolError, "punch: invalid result frame")));
                          return false;
                        }
                        if (result->ok) {
                          PublishPunchWinnerAddrs(runtime_, target_peer_id, result->winner_multiaddr);
                          (*finish)(*result);
                        } else {
                          // The introducer's refusal, by its code (docs/ERRORS.md).
                          const Err code =
                              result->refusal == PunchRefusal::TargetUnknown ? Err::TargetUnknown
                              : result->refusal == PunchRefusal::Declined    ? Err::Declined
                              : result->refusal == PunchRefusal::NoPath || result->refusal == PunchRefusal::NoCandidates
                                  ? Err::PunchFailed
                              : result->refusal == PunchRefusal::BadVersion ? Err::VersionMismatch
                                                                            : Err::ProtocolError;
                          (*finish)(PunchRoe::error(Failure::Of(
                              code, detail::AppendFrom("punch: introducer refused", "introducer",
                                                       result->error.empty() ? "punch failed" : result->error))));
                        }
                        return false;
                      }
                      if (op == "sync") {
                        auto sync = DecodePunchSync(*root);
                        if (!sync) {
                          (*finish)(PunchRoe::error(Failure::Of(Err::ProtocolError, "punch: invalid sync frame")));
                          return false;
                        }
                        auto run_burst = [this, finish, target_peer_id, sync = *sync]() mutable {
                          // The target alone is booked, at the addresses that name it (the introducer's word for
                          // where it is), and the book is put back when the burst ends without it (docs/PEER_REACH.md
                          // § 4.2b).
                          std::vector<std::string> target_addrs;
                          for (const std::string& ma : SanitizePunchAddrs(sync.peer_addrs)) {
                            if (auto parsed = pp::amp::ParseAdpMultiaddr(ma);
                                parsed && !target_peer_id.empty() && parsed->peer_id == target_peer_id) {
                              target_addrs.push_back(ma);
                            }
                          }
                          const std::shared_ptr<JobBookings::Booking> booked =
                              target_addrs.empty() ? nullptr
                                                   : JobBookings::Of(runtime_)->Book(target_peer_id, target_addrs);
                          auto apply = [this, finish, target_peer_id, booked,
                                        epoch = sync.epoch_id](PunchBurstResult burst) {
                            PublishIfPunchConnected(runtime_, target_peer_id, burst);
                            if (booked) {
                              booked->End(/*keep=*/burst.ok &&
                                          !burst.dialed.empty()); // kept only where the link stands
                            }
                            PunchResult result;
                            result.epoch_id = epoch;
                            result.ok = burst.ok;
                            result.winner_multiaddr = burst.dialed;
                            result.error = burst.ok ? "" : burst.error;
                            if (burst.ok) {
                              (*finish)(result);
                            } else {
                              (*finish)(PunchRoe::error(Failure::Of(
                                  Err::PunchFailed, burst.error.empty() ? "punch burst failed" : burst.error)));
                            }
                          };
                          const int burst_window = sync.window_ms > 0 ? sync.window_ms : 2000;
                          PrimeThenBurst(runtime_, sync.peer_addrs, std::chrono::milliseconds(burst_window),
                                         [apply = std::move(apply)](pp::amp::BurstDialResult r) mutable {
                                           apply(ToPunchBurst(std::move(r)));
                                         });
                        };
                        // Leave mux before dial/burst start.
                        PostStrand(std::move(run_burst));
                        return true;
                      }
                      return true;
                    });
                if (!*session_holder || !(*session_holder)->Send(JsonToBody(request_json))) {
                  (*finish)(PunchRoe::error(Failure::Of(Err::ProtocolError, "punch: failed to send connect")));
                  return;
                }
                // Overall attempt deadline on Amp clock.
                const auto attempt_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
                if (attempt_ms.count() > 0) {
                  runtime_.PostAfter(attempt_ms, [finish, settled]() {
                    if (!settled->load(std::memory_order_acquire)) {
                      (*finish)(PunchRoe::error(Failure::Of(Err::Timeout, "punch: cold punch timed out")));
                    }
                  });
                }
              });
        });
  });
}

} // namespace pp::mesh
