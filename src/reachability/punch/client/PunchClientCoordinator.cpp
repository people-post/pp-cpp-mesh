#include "mesh/reachability/punch/client/PunchClientCoordinator.h"

#include <algorithm>

#include "mesh/reachability/punch/PunchBurst.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/AdpMultiaddr.h"
#include "mesh/reachability/punch/PunchLogic.h"
#include "common/SettledWait.h"
#include "common/ValueJson.h"
#include "mesh/shared/AmpChannelOpen.h"

#include <atomic>
#include <chrono>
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
                                               std::function<void(PunchRoe)> on_done, int window_ms) {
  RunPunchAsync(introducer_peer_key, target_peer_id, my_addrs, window_ms, "cold", std::move(on_done));
}

void PunchClientCoordinator::TryColdPunchOnLinkAsync(const std::string& introducer_peer_key,
                                                     const pp::amp::LinkHandle introducer_link,
                                                     const std::string& target_peer_id,
                                                     const std::vector<std::string>& my_addrs,
                                                     std::function<void(PunchRoe)> on_done, int window_ms) {
  RunPunchAsync(introducer_peer_key, target_peer_id, my_addrs, window_ms, "cold", std::move(on_done), introducer_link);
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
  std::string remote_peer_id;
  for (const std::string& ma : sanitized) {
    if (auto parsed = pp::amp::ParseAdpMultiaddr(ma)) {
      if (!parsed->peer_id.empty()) {
        (void)runtime_.RegisterEndpoint(parsed->peer_id, ma,
                                        pp::amp::AddressProof::Unproven); // the peer's word, through signaling
        if (remote_peer_id.empty()) {
          remote_peer_id = parsed->peer_id;
        }
      }
    }
  }
  const int burst_window = window_ms > 0 ? window_ms : 2000;
  PrimeThenBurst(runtime_, sanitized, std::chrono::milliseconds(burst_window),
                 [this, on_done = std::move(on_done), remote_peer_id](pp::amp::BurstDialResult r) mutable {
                   PunchBurstResult burst = ToPunchBurst(std::move(r));
                   PublishIfPunchConnected(runtime_, remote_peer_id, burst);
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
                                           const std::optional<pp::amp::LinkHandle> on_link) {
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
  if (!AllowsTarget(target_peer_id)) {
    (*finish_once)(PunchRoe::error(OutsideAudience()));
    return;
  }
  if (!on_link && !runtime_.GetLinkSnapshot(introducer_peer_key).has_endpoint) {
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
  // Once the channel to the introducer has its id: wait for it to open, bind it, send the connect.
  auto on_channel = [this, introducer_peer_key, on_link, target_peer_id, request_json, finish, session_holder, deadline,
                     read_timeout, settled](pp::amp::ChannelRoe channel) mutable {
    if (!channel) {
      (*finish)(PunchRoe::error(WrapPunchLinkFailure(channel.error())));
      return;
    }
    auto on_open = [this, introducer_peer_key, on_link, channel_id = *channel, target_peer_id, request_json, finish,
                    session_holder, deadline, read_timeout, settled](const pp::amp::ChannelOpenRoe& opened) mutable {
      // Stopped while waiting: as a refused open (the poll this replaced checked it each turn).
      if (!opened || !IsStarted()) {
        (*finish)(PunchRoe::error(Failure::Of(Err::ChannelFailed, "punch: introducer channel open failed")));
        return;
      }
      const pp::amp::LinkHandle link = on_link ? *on_link : runtime_.SnapshotByDialKey(introducer_peer_key).handle;
      const auto state = runtime_.GetChannelState(link, channel_id);
      if (!state || *state != pp::amp::ChannelState::Open) {
        (*finish)(PunchRoe::error(Failure::Of(Err::ChannelFailed, "punch: introducer channel open failed")));
        return;
      }
      *session_holder = runtime_.BindChannel(
          link, channel_id, PunchJsonChannelPolicy(read_timeout),
          [this, finish, target_peer_id](Roe<std::vector<uint8_t>> frame) {
            if (!frame) {
              (*finish)(PunchRoe::error(Failure::Of(Err::ChannelFailed, "punch: failed to read introducer frame")));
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
                (*finish)(PunchRoe::error(
                    Failure::Of(code, detail::AppendFrom("punch: introducer refused", "introducer",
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
                for (const std::string& ma : SanitizePunchAddrs(sync.peer_addrs)) {
                  if (auto parsed = pp::amp::ParseAdpMultiaddr(ma)) {
                    if (!parsed->peer_id.empty()) {
                      // The introducer's word for where the peer is.
                      (void)runtime_.RegisterEndpoint(parsed->peer_id, ma, pp::amp::AddressProof::Unproven);
                    }
                  }
                }
                auto apply = [this, finish, target_peer_id, epoch = sync.epoch_id](PunchBurstResult burst) {
                  PublishIfPunchConnected(runtime_, target_peer_id, burst);
                  PunchResult result;
                  result.epoch_id = epoch;
                  result.ok = burst.ok;
                  result.winner_multiaddr = burst.dialed;
                  result.error = burst.ok ? "" : burst.error;
                  if (burst.ok) {
                    (*finish)(result);
                  } else {
                    (*finish)(PunchRoe::error(
                        Failure::Of(Err::PunchFailed, burst.error.empty() ? "punch burst failed" : burst.error)));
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
    };
    if (on_link) {
      const auto remaining = std::max(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()),
                                      std::chrono::milliseconds(0));
      runtime_.AwaitChannelOpen(*on_link, *channel, remaining, std::move(on_open));
    } else {
      AmpAwaitChannelOpen(runtime_, introducer_peer_key, *channel, deadline, std::move(on_open));
    }
  };
  if (on_link) {
    // On the link the caller took: one that went answers LinkFailed (another introducer may help), and nothing dials.
    runtime_.OpenChannel(*on_link, kAmpPunchProtocolId, PunchJsonChannelPolicy(read_timeout), std::move(on_channel));
    return;
  }
  runtime_.EnsureAssociation(introducer_peer_key, [this, introducer_peer_key, finish, read_timeout,
                                                   on_channel = std::move(on_channel)](pp::amp::LinkRoe assoc) mutable {
    if (!assoc) {
      (*finish)(PunchRoe::error(WrapPunchLinkFailure(assoc.error())));
      return;
    }
    runtime_.OpenChannel(introducer_peer_key, kAmpPunchProtocolId, PunchJsonChannelPolicy(read_timeout),
                         std::move(on_channel));
  });
}

} // namespace pp::mesh
