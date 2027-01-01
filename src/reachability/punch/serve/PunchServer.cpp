#include "mesh/reachability/punch/serve/PunchServer.h"

#include "mesh/reachability/punch/PunchBurst.h"
#include "common/metrics/MetricsRegistry.h"

#include "amp/L3/ChannelSession.h"
#include "amp/link/AdpMultiaddr.h"
#include "mesh/l4/shared/WireVersion.h"
#include "mesh/reachability/PunchTargetAdmission.h"
#include "mesh/reachability/punch/PunchLogic.h"
#include "mesh/shared/JobBookings.h"
#include "common/Logger.h"
#include "common/ValueJson.h"
#include "common/Lifetime.h"
#include "common/LogText.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
namespace pp::mesh {
namespace {

logging::Logger& AmpPunchLog() {
  static logging::Logger log = logging::getLogger("AmpPunch");
  return log;
}

using Clock = std::chrono::steady_clock;

std::vector<uint8_t> JsonToBody(const std::string& json_utf8) {
  return {json_utf8.begin(), json_utf8.end()};
}

std::string MakeEpochId(const std::string& local_peer_id) {
  const auto ticks = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
  return "ep-" + local_peer_id.substr(0, std::min<size_t>(local_peer_id.size(), 8)) + "-" + std::to_string(ticks);
}

} // namespace

struct PunchServer::Impl {
  explicit Impl(MetricsRegistry& registry) : metrics(registry) {}

  pp::amp::AmpRuntime* runtime = nullptr;
  /** This mesh's operator metrics (its MeshHost's registry). */
  MetricsRegistry& metrics;
  std::atomic<bool> stopped{false};
  /** Guards protocol-handler raw Impl* past Stop (docs/LIFETIME.md; cpp-source-layout § 12 rule 7). */
  pp::Lifetime deferred;
  std::vector<std::string>* local_addrs = nullptr;
  std::atomic<const AddressDisclosureGate*> disclosure{nullptr};
  std::atomic<bool> introducer{true};
  /** The offers this host takes as a target, and their sessions' places (docs/PEER_REACH.md § 4.2b). */
  PunchTargetAdmission admission;
  /** An introducer whose last link went has its counts dropped (its sessions' channels went with it). */
  pp::amp::LinkEventListenerId link_listener = 0;
  /**
   * A session's place as a target, from its accepted offer; null before. Held by the session's channel callback and by
   * its burst, so it goes back when both are gone, however the session ended.
   */
  using SlotHolder = std::shared_ptr<std::shared_ptr<PunchTargetAdmission::Slot>>;

  /** Non-teardown SM work on AmpRuntime IO strand (connect/offer continuations). */
  void PostStrand(std::function<void()> fn) {
    if (!fn) {
      return;
    }
    if (runtime) {
      runtime->PostToIo(std::move(fn));
      return;
    }
    fn();
  }

  /** Teardown lane — Abort / Close / on_done (AmpRuntime::PostDeferred). */
  void PostDeferred(std::function<void()> fn) {
    if (!fn) {
      return;
    }
    if (runtime) {
      runtime->PostDeferred(std::move(fn));
      return;
    }
    fn();
  }

  void FailSession(const std::shared_ptr<pp::amp::ChannelSession>& session, const std::string& epoch_id,
                   const PunchRefusal refusal, const std::string& error) {
    AmpPunchLog().warning << "punch introduce failed epoch=" << logging::LogOutsideText(epoch_id)
                          << " code=" << PunchRefusalWire(refusal) << " error=" << error;
    PunchResult result;
    result.epoch_id = epoch_id;
    result.ok = false;
    result.refusal = refusal;
    result.error = error;
    (void)session->Send(JsonToBody(EncodePunchResult(result)));
    PostDeferred([session]() {
      if (session) {
        session->Close();
      }
    });
  }

  /** The endpoint our ADP link to `peer_id` sees — the peer's NAT mapping toward us. */
  std::optional<std::string> ObservedAddrFor(const std::string& peer_id) {
    if (peer_id.empty()) {
      return std::nullopt;
    }
    std::optional<pp::adp::IpEndpoint> remote;
    for (const pp::amp::LinkSnapshotEx& link : runtime->LinksOfPeer(peer_id)) {
      if (link.transport == pp::amp::TransportClass::Adp) {
        remote = link.remote;
        break;
      }
    }
    if (!remote) {
      return std::nullopt;
    }
    auto ma = pp::amp::FormatAdpMultiaddr(*remote, peer_id);
    return ma ? std::optional<std::string>(*ma) : std::nullopt;
  }

  /** The endpoint the ADP link `link` sees for its peer — nothing once that link is gone, or for a carried one. */
  std::optional<std::string> ObservedAddrOfLink(const pp::amp::LinkHandle link) {
    const std::optional<pp::amp::LinkSnapshotEx> snapshot = runtime->SnapshotOf(link);
    if (!snapshot || snapshot->transport != pp::amp::TransportClass::Adp || !snapshot->remote) {
      return std::nullopt;
    }
    auto ma = pp::amp::FormatAdpMultiaddr(*snapshot->remote, snapshot->peer_id);
    return ma ? std::optional<std::string>(*ma) : std::nullopt;
  }

  void SendSyncPair(const std::shared_ptr<pp::amp::ChannelSession>& initiator_session,
                    const std::shared_ptr<pp::amp::ChannelSession>& target_session,
                    const std::string& initiator_peer_id, const std::string& epoch_id, int window_ms,
                    const PunchConnectRequest& req, const pp::amp::LinkHandle target_link,
                    const PunchCandidates& candidates) {
    // Each side bursts to the other's self-reported candidates led by what we observe for it: the target's from the
    // link the introduction went over.
    PunchSync sync_to_initiator;
    sync_to_initiator.epoch_id = epoch_id;
    sync_to_initiator.peer_addrs = WithObservedPunchAddr(ObservedAddrOfLink(target_link), candidates.addrs);
    sync_to_initiator.window_ms = window_ms;

    PunchSync sync_to_target;
    sync_to_target.epoch_id = epoch_id;
    sync_to_target.peer_addrs = WithObservedPunchAddr(ObservedAddrFor(initiator_peer_id), req.addrs);
    AmpPunchLog().info << "punch introduce epoch=" << epoch_id << " initiator_addrs="
                       << (sync_to_target.peer_addrs.empty() ? std::string("-")
                                                             : logging::LogAddress(sync_to_target.peer_addrs.front()))
                       << " (" << sync_to_target.peer_addrs.size() << ") target_addrs="
                       << (sync_to_initiator.peer_addrs.empty()
                               ? std::string("-")
                               : logging::LogAddress(sync_to_initiator.peer_addrs.front()))
                       << " (" << sync_to_initiator.peer_addrs.size() << ")";
    sync_to_target.window_ms = window_ms;

    if (!initiator_session->Send(JsonToBody(EncodePunchSync(sync_to_initiator)))) {
      FailSession(initiator_session, epoch_id, PunchRefusal::SendFailed, "punch: failed to send sync to initiator");
      return;
    }
    if (target_session && !target_session->IsClosed()) {
      if (!target_session->Send(JsonToBody(EncodePunchSync(sync_to_target)))) {
        FailSession(initiator_session, epoch_id, PunchRefusal::SendFailed, "punch: failed to send sync to target");
        return;
      }
    }
    // Never Tick here: the next drive flushes outbound.
  }

  /**
   * Introducer side of ACP: open punch channel to target, offer, then sync both ends.
   * Fully async: continuations run on the IO strand via callbacks / PostStrand.
   */
  void RunIntroducerConnect(const std::shared_ptr<pp::amp::ChannelSession>& initiator_session,
                            const std::string& initiator_peer_id, PunchConnectRequest req) {
    if (stopped.load(std::memory_order_acquire) || !runtime) {
      return;
    }
    const int window_ms = req.window_ms > 0 ? req.window_ms : 2000;
    const std::string epoch_id = MakeEpochId(runtime->LocalPeerId());
    const auto deadline = Clock::now() + std::chrono::milliseconds(window_ms + 3000);

    // Only over a link to the target that is up now: an introduction starts no dial.
    const std::optional<pp::amp::LinkHandle> target_link = runtime->ConnectedLinkFor(req.target_peer_id);
    if (!target_link) {
      FailSession(initiator_session, epoch_id, PunchRefusal::TargetUnknown, "punch: no link to the target is up");
      return;
    }
    const pp::amp::LinkHandle link = *target_link;
    // The target is the PeerId asked for: a link found by another of this node's keys for it is not introduced over.
    if (const std::optional<pp::amp::LinkSnapshotEx> target = runtime->SnapshotOf(link);
        !target || target->peer_id != req.target_peer_id) {
      FailSession(initiator_session, epoch_id, PunchRefusal::TargetUnknown, "punch: no link to the target is up");
      return;
    }

    // The target leg's session, once bound (BindChannel, when its channel opened); empty before.
    auto target_holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
    auto target_settled = std::make_shared<std::atomic<bool>>(false);
    auto finish_candidates = [this, target_settled, target_holder, initiator_session, initiator_peer_id, epoch_id,
                              window_ms, req, link](CodedRoe<PunchCandidates, PunchErr> value) {
      if (target_settled->exchange(true, std::memory_order_acq_rel)) {
        return;
      }
      const std::shared_ptr<pp::amp::ChannelSession> target_session = *target_holder; // empty: never bound
      // Stay on strand: candidate frames may arrive under mux — continue via PostStrand.
      PostStrand([this, target_session, initiator_session, initiator_peer_id, epoch_id, window_ms, req, link,
                  value = std::move(value)]() mutable {
        if (stopped.load(std::memory_order_acquire) || !runtime) {
          if (target_session) {
            target_session->Close();
          }
          return;
        }
        if (!value) {
          if (target_session) {
            target_session->Close();
          }
          // The target leg's failure, as the initiator's refusal: it declined us, or this
          // introducer could not get to it (the initiator then asks another) — a target of another
          // link version (VersionMismatch) included: an introducer of its version may.
          const PunchErr leg = value.error().GetCode();
          FailSession(initiator_session, epoch_id,
                      leg == PunchErr::Declined                                    ? PunchRefusal::Declined
                      : leg == PunchErr::ProtocolError || leg == PunchErr::Generic ? PunchRefusal::Generic
                                                                                   : PunchRefusal::TargetUnknown,
                      value.error().message);
          return;
        }
        if (SanitizePunchAddrs(value->addrs).empty()) {
          if (target_session) {
            target_session->Close();
          }
          FailSession(initiator_session, epoch_id, PunchRefusal::NoCandidates, "punch: target returned no candidates");
          return;
        }
        SendSyncPair(initiator_session, target_session, initiator_peer_id, epoch_id, window_ms, req, link, *value);
      });
    };

    const auto read_timeout = PunchRemainingTimeout(deadline);
    runtime->OpenChannel(
        link, kAmpPunchProtocolId, PunchJsonChannelPolicy(read_timeout),
        [this, link, initiator_peer_id, req, epoch_id, window_ms, finish_candidates, target_holder, deadline,
         read_timeout](pp::amp::ChannelRoe channel) mutable {
          if (!channel) {
            finish_candidates(CodedRoe<PunchCandidates, PunchErr>::error(WrapPunchLinkFailure(channel.error())));
            return;
          }
          const auto remaining =
              std::max(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()),
                       std::chrono::milliseconds(0));
          runtime->AwaitChannelOpen(
              link, *channel, remaining,
              [this, link, channel_id = *channel, initiator_peer_id, req, epoch_id, window_ms, finish_candidates,
               target_holder, read_timeout](const pp::amp::ChannelOpenRoe& opened) mutable {
                // Stopped while waiting: as a refused open (the poll this replaced checked it each turn).
                if (!opened || stopped.load(std::memory_order_acquire)) {
                  finish_candidates(CodedRoe<PunchCandidates, PunchErr>::error(
                      PunchFailure::Of(PunchErr::ChannelFailed, "punch: target channel open failed")));
                  return;
                }
                const auto state = runtime->GetChannelState(link, channel_id);
                if (!state || *state != pp::amp::ChannelState::Open) {
                  finish_candidates(CodedRoe<PunchCandidates, PunchErr>::error(
                      PunchFailure::Of(PunchErr::ChannelFailed, "punch: target channel open failed")));
                  return;
                }
                *target_holder = runtime->BindChannel(
                    link, channel_id, PunchJsonChannelPolicy(read_timeout),
                    [finish_candidates](Roe<std::vector<uint8_t>> frame) {
                      if (!frame) {
                        finish_candidates(CodedRoe<PunchCandidates, PunchErr>::error(
                            PunchFailure::Of(PunchErr::ProtocolError, "punch: failed to read target candidates")));
                        return false;
                      }
                      auto root = common::TryParseObject(std::string(frame->begin(), frame->end()));
                      if (!root) {
                        finish_candidates(CodedRoe<PunchCandidates, PunchErr>::error(
                            PunchFailure::Of(PunchErr::ProtocolError, "punch: invalid target candidates json")));
                        return false;
                      }
                      if (auto refused = DecodePunchResult(*root); refused && !refused->ok) {
                        finish_candidates(CodedRoe<PunchCandidates, PunchErr>::error(PunchFailure::Of(
                            refused->refusal == PunchRefusal::Declined ? PunchErr::Declined : PunchErr::PunchFailed,
                            detail::AppendFrom("punch: target refused", "target", refused->error))));
                        return false;
                      }
                      auto decoded = DecodePunchCandidates(*root);
                      if (!decoded) {
                        finish_candidates(CodedRoe<PunchCandidates, PunchErr>::error(
                            PunchFailure::Of(PunchErr::ProtocolError, "punch: target candidates decode failed")));
                        return false;
                      }
                      finish_candidates(*decoded);
                      return true; // keep open for sync
                    });

                PunchOffer offer;
                offer.initiator_peer_id = initiator_peer_id;
                offer.addrs = SanitizePunchAddrs(req.addrs);
                offer.epoch_id = epoch_id;
                offer.window_ms = window_ms;
                if (!*target_holder || !(*target_holder)->Send(JsonToBody(EncodePunchOffer(offer)))) {
                  finish_candidates(CodedRoe<PunchCandidates, PunchErr>::error(
                      PunchFailure::Of(PunchErr::ProtocolError, "punch: failed to send offer")));
                  return;
                }
              });
        });
  }

  void RunBurstAndReply(const std::shared_ptr<pp::amp::ChannelSession>& session, PunchSync sync,
                        std::string remote_peer_id, const SlotHolder& slot) {
    if (stopped.load(std::memory_order_acquire) || !runtime) {
      return;
    }
    // The burst books its own peer alone, the offer's initiator, at the addresses that name it (the introducer's
    // word), and the book is put back when it ends without that peer (docs/PEER_REACH.md § 4.2b). An initiator the
    // offer did not name has nothing booked.
    std::vector<std::string> initiator_addrs;
    for (const std::string& ma : SanitizePunchAddrs(sync.peer_addrs)) {
      if (auto parsed = pp::amp::ParseAdpMultiaddr(ma);
          parsed && !remote_peer_id.empty() && parsed->peer_id == remote_peer_id) {
        initiator_addrs.push_back(ma);
      }
    }
    std::shared_ptr<JobBookings> booked = initiator_addrs.empty() ? nullptr : JobBookings::Of(*runtime);
    if (booked) {
      booked->Book(remote_peer_id, initiator_addrs);
    }
    auto complete = std::make_shared<std::function<void(PunchBurstResult)>>();
    // The burst holds the session's place too: the channel may end before it does.
    *complete = [this, session, sync, remote_peer_id, booked, held = *slot](PunchBurstResult burst) mutable {
      if (stopped.load(std::memory_order_acquire) || !runtime || !session) {
        if (booked) {
          booked->End(remote_peer_id);
        }
        return;
      }
      std::string remote_id = remote_peer_id;
      if (remote_id.empty()) {
        for (const std::string& ma : sync.peer_addrs) {
          if (auto parsed = pp::amp::ParseAdpMultiaddr(ma)) {
            remote_id = parsed->peer_id;
            break;
          }
        }
      }
      PublishIfPunchConnected(*runtime, remote_id, burst);
      if (booked) {
        booked->End(remote_peer_id, /*keep=*/burst.ok);
      }
      PunchResult result;
      result.epoch_id = sync.epoch_id;
      result.ok = burst.ok;
      result.winner_multiaddr = burst.dialed;
      result.refusal = burst.ok ? PunchRefusal::Ok : PunchRefusal::NoPath;
      result.error = burst.ok ? "" : burst.error;
      (void)session->Send(JsonToBody(EncodePunchResult(result)));
      PostDeferred([session]() {
        if (session) {
          session->Close();
        }
      });
    };
    const int window = sync.window_ms > 0 ? sync.window_ms : 2000;
    PrimeThenBurst(*runtime, sync.peer_addrs, std::chrono::milliseconds(window),
                   [complete](pp::amp::BurstDialResult r) { (*complete)(ToPunchBurst(std::move(r))); });
  }

  /** pp_punch_served_total{role}: an operator metric. */
  void CountServed(const char* role) {
    metrics.Counter("pp_punch_served_total", "Punch requests this node served, by role.", {{"role", role}}).Inc();
  }

  void HandleInboundFrame(const std::shared_ptr<pp::amp::ChannelSession>& session, const std::string& remote_peer_id,
                          const std::shared_ptr<std::string>& phase,
                          const std::shared_ptr<std::string>& punch_remote_peer_id, const SlotHolder& slot,
                          const std::string& json_utf8) {
    if (stopped.load(std::memory_order_acquire) || !runtime || !session) {
      return;
    }
    // While we introduce or burst, the opener's answer (a result) is already coming: a stray frame then changes
    // nothing. While we wait for its next frame, every frame is answered — the opener must not wait out its
    // deadline on one we cannot use (docs/ERRORS.md § Versions).
    if (*phase != "await_first" && *phase != "await_sync") {
      return;
    }
    // Refuse once: the session ends with this result.
    auto refuse = [this, &session, &phase](const PunchRefusal refusal, const std::string& error) {
      *phase = "refused";
      FailSession(session, "", refusal, error);
    };
    auto root = common::TryParseObject(json_utf8);
    if (!root) {
      refuse(PunchRefusal::BadRequest, "punch: invalid json");
      return;
    }
    // The version first, before the op: a newer one is named, not misread.
    if (auto newer = NewerWireVersion(*root, "v", kPunchWireVersion)) {
      refuse(PunchRefusal::BadVersion, "punch: unsupported version " + std::to_string(*newer));
      return;
    }
    const std::string op = PunchOp(*root).value_or("");
    if (op == "connect" && *phase == "await_first") {
      if (!introducer.load(std::memory_order_acquire)) {
        // A target only: as an introducer that cannot reach the target, so the initiator asks another.
        refuse(PunchRefusal::TargetUnknown, "punch: this node introduces no one");
        return;
      }
      auto req = DecodePunchConnect(*root);
      if (!req) {
        refuse(PunchRefusal::BadRequest, "punch: invalid connect");
        return;
      }
      *phase = "introducing";
      CountServed("introducer");
      RunIntroducerConnect(session, remote_peer_id, *req);
      return;
    }
    if (op == "offer" && *phase == "await_first") {
      auto offer = DecodePunchOffer(*root);
      if (!offer) {
        refuse(PunchRefusal::BadRequest, "punch: invalid offer");
        return;
      }
      if (!AllowsDirect(disclosure.load(std::memory_order_acquire), offer->initiator_peer_id)) {
        // Our candidates and burst would hand this initiator our IP.
        AmpPunchLog().info << "punch target declined epoch=" << logging::LogOutsideText(offer->epoch_id)
                           << " (initiator outside the direct-connections audience)";
        CountServed("target_declined");
        *phase = "refused";
        FailSession(session, offer->epoch_id, PunchRefusal::Declined, "punch: target declines this initiator");
        return;
      }
      // Counted before anything is booked or dialled: past a cap, declined at once.
      *slot = admission.Admit(remote_peer_id);
      if (!*slot) {
        AmpPunchLog().info << "punch target declined epoch=" << logging::LogOutsideText(offer->epoch_id)
                           << " (offers at their cap)";
        CountServed("target_busy");
        *phase = "refused";
        FailSession(session, offer->epoch_id, PunchRefusal::Declined, "punch: target busy");
        return;
      }
      *phase = "await_sync";
      CountServed("target");
      *punch_remote_peer_id = offer->initiator_peer_id;
      PunchCandidates reply;
      reply.peer_id = runtime->LocalPeerId();
      reply.addrs = local_addrs ? SanitizePunchAddrs(*local_addrs) : std::vector<std::string>{};
      reply.nonce = offer->epoch_id;
      if (!session->Send(JsonToBody(EncodePunchCandidates(reply)))) {
        *phase = "refused";
        FailSession(session, offer->epoch_id, PunchRefusal::SendFailed, "punch: failed to send candidates");
        return;
      }
      return;
    }
    if (op == "sync" && *phase == "await_sync") {
      auto sync = DecodePunchSync(*root);
      if (!sync) {
        refuse(PunchRefusal::BadRequest, "punch: invalid sync");
        return;
      }
      *phase = "bursting";
      RunBurstAndReply(session, *sync, *punch_remote_peer_id, slot);
      return;
    }
    // An op we do not know (a newer peer's), or one this phase does not take: say so.
    refuse(PunchRefusal::BadRequest, "punch: unexpected op '" + op + "' (" + *phase + ")");
  }

  void HandleInboundOnLink(pp::amp::LinkHandle handle, const std::string& remote_peer_id_in, uint32_t channel_id) {
    if (stopped.load(std::memory_order_acquire) || !runtime || remote_peer_id_in.empty()) {
      return;
    }
    const std::string remote_peer_id = remote_peer_id_in;
    auto session_holder = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
    auto phase = std::make_shared<std::string>("await_first");
    auto punch_remote_peer_id = std::make_shared<std::string>();
    auto slot = std::make_shared<std::shared_ptr<PunchTargetAdmission::Slot>>();
    *session_holder = runtime->BindChannel(
        handle, channel_id, PunchJsonChannelPolicy(std::chrono::milliseconds{8000}),
        [this, session_holder, remote_peer_id, phase, punch_remote_peer_id, slot](Roe<std::vector<uint8_t>> frame) {
          auto session = *session_holder;
          if (!session || !frame || stopped.load(std::memory_order_acquire)) {
            return false;
          }
          const std::string json_utf8(frame->begin(), frame->end());
          // Leave the mux stack before any dial/park/burst (Windows nested Drive UAF).
          PostStrand([this, session, remote_peer_id, phase, punch_remote_peer_id, slot, json_utf8]() {
            HandleInboundFrame(session, remote_peer_id, phase, punch_remote_peer_id, slot, json_utf8);
          });
          return true; // keep open across connect/offer → sync
        });
  }
};

PunchServer::PunchServer(pp::amp::AmpRuntime& runtime, MetricsRegistry& metrics)
    : impl_(std::make_unique<Impl>(metrics)), runtime_(runtime) {
  impl_->runtime = &runtime_;
  impl_->local_addrs = &local_addrs_;
}

PunchServer::~PunchServer() {
  Stop();
}

void PunchServer::SetAddressDisclosure(const AddressDisclosureGate* gate) {
  impl_->disclosure.store(gate, std::memory_order_release);
}

void PunchServer::SetIntroducer(const bool on) {
  impl_->introducer.store(on, std::memory_order_release);
}

bool PunchServer::Introduces() const {
  return impl_->introducer.load(std::memory_order_acquire);
}

void PunchServer::SetLocalCandidateAddrs(std::vector<std::string> addrs) {
  local_addrs_ = SanitizePunchAddrs(std::move(addrs));
}

void PunchServer::Start() {
  if (started_) {
    return;
  }
  started_ = true;
  impl_->stopped.store(false, std::memory_order_release);
  impl_->link_listener =
      runtime_.AddLinkEventListener(impl_->deferred.Bind([impl = impl_.get()](const pp::amp::LinkEvent& event) {
        if (event.kind == pp::amp::LinkEvent::Kind::Dropped && !event.peer_id.empty() &&
            !impl->runtime->IsConnected(event.peer_id)) {
          impl->admission.DropIntroducer(event.peer_id);
        }
      }));
  runtime_.SetProtocolHandler(
      kAmpPunchProtocolId,
      impl_->deferred.Bind(
          [impl = impl_.get()](pp::amp::LinkHandle handle, const std::string& remote_peer_id, uint32_t channel_id) {
            impl->HandleInboundOnLink(handle, remote_peer_id, channel_id);
          }));
}

void PunchServer::Stop() {
  // Idempotent: the destructor Stops again, possibly after MeshHost::Stop freed the runtime.
  if (!started_) {
    return;
  }
  started_ = false;
  impl_->stopped.store(true, std::memory_order_release);
  runtime_.RemoveProtocolHandler(kAmpPunchProtocolId);
  runtime_.RemoveLinkEventListener(impl_->link_listener);
  impl_->deferred.Invalidate();
}

} // namespace pp::mesh
