#include "mesh/reach/PunchIntroducerWalk.h"
#include "mesh/host/ChatPeerLinks.h"
#include "mesh/host/MeshHostInternal.h"

#include "mesh/reach/PeerReachSelect.h"
#include "mesh/reachability/punch/AmpPunchCoordinator.h"
#include "mesh/reachability/punch/PunchLogic.h"
#include "mesh/reachability/punch/PunchOnLinkInternal.h"
#include "common/LogText.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <unordered_set>
namespace pp::mesh {
namespace {

using Err = PunchIntroducerWalk::Err;
using Failure = PunchIntroducerWalk::Failure;

void CompletePunch(const PunchIntroducerWalk::Done& on_done, AmpPunchCoordinator::PunchRoe punched) {
  if (!punched) {
    on_done(PunchIntroducerWalk::WrapPunchFailure(punched.error()));
  } else if (!punched->ok) {
    on_done(Failure::Of(Err::NoPath, punched->error.empty() ? "punch failed" : punched->error));
  } else {
    on_done(PunchIntroducerWalk::WalkRoe());
  }
}

} // namespace

PunchIntroducerWalk::Failure PunchIntroducerWalk::WrapPunchFailure(const PunchFailure& punch) {
  Err code = Err::Failed;
  switch (punch.GetCode()) {
    case PunchErr::NotStarted:
      code = Err::Unavailable;
      break;
    case PunchErr::Declined:
      code = Err::Declined;
      break;
    case PunchErr::PunchFailed:
      code = Err::NoPath;
      break;
    case PunchErr::OutsideAudience:
      code = Err::OutsideAudience;
      break;
    default:
      code = Err::Failed;
      break;
  }
  return Failure::Of(code, detail::AppendFrom("punch walk: punch failed", "punch", punch.message));
}

bool PunchIntroducerWalk::AnotherIntroducerMayHelp(const PunchErr code) {
  return code == PunchErr::TargetUnknown || code == PunchErr::EndpointNotRegistered || code == PunchErr::LinkFailed ||
         code == PunchErr::ChannelFailed || code == PunchErr::VersionMismatch;
}

PunchIntroducerWalk::PunchIntroducerWalk() {
  redirectLogger("PunchIntroducerWalk");
}

void PunchIntroducerWalk::SetDeps(PunchIntroducerDeps deps) {
  deps_ = std::move(deps);
}

void PunchIntroducerWalk::SetSignalingPunch(SignalingPunchFn punch) {
  signaling_punch_ = std::move(punch);
}

std::function<void(std::function<void()>)> PunchIntroducerWalk::PostIo() const {
  MeshHost* m = mesh();
  auto chat = m ? MeshHostInternal::ChatDeps(*m) : std::nullopt;
  return chat ? chat->io.post_io : std::function<void(std::function<void()>)>{};
}

void PunchIntroducerWalk::TryColdPunchAsync(const std::string& target_peer_id, Done on_done) {
  MeshHost* m = mesh();
  auto circuit = m ? MeshHostInternal::CircuitDeps(*m) : std::nullopt;
  auto* punch = m ? MeshHostInternal::AmpPunch(*m) : nullptr;
  if (!circuit || !punch || !punch->IsStarted()) {
    on_done(Failure::Of(Err::Unavailable, "amp punch unavailable"));
    return;
  }
  if (!MeshHostInternal::AllowsDirect(*m, target_peer_id)) {
    on_done(Failure::Of(Err::OutsideAudience, "punch walk: the target is outside the direct-connections audience"));
    return;
  }
  IChatPeerLinks* links = &circuit->links;
  MeshPunchIntroducers introducers = deps_.introducers ? deps_.introducers() : MeshPunchIntroducers{};
  // A contact is a peer: one outside the audience is asked only over a link that is up when it is picked, never
  // dialled for this. A seed is a third party, asked as any introducer.
  auto link_only = std::make_shared<std::unordered_set<std::string>>();
  for (const std::string& id : introducers.contact_peer_ids) {
    if (!MeshHostInternal::AllowsDirect(*m, id) &&
        std::find(introducers.seed_peer_ids.begin(), introducers.seed_peer_ids.end(), id) ==
            introducers.seed_peer_ids.end()) {
      link_only->insert(id);
    }
  }
  auto is_conn = [links](const std::string& id) { return links->IsConnected(id); };
  // Dialable now: an address, and not held down by the record (a link that is up counts whatever it says).
  auto has_ep = [links, link_only, facts = deps_.reach_facts, now = PeerReachRecord::NowMs()](const std::string& id) {
    if (link_only->contains(id)) {
      return links->IsConnected(id);
    }
    if (!links->GetLinkSnapshot(id).has_endpoint) {
      return false;
    }
    return links->IsConnected(id) || !facts || !ReachHeldDown(facts(id), now);
  };

  // If the first introducer misses (target unknown / channel fail), try the next. The attempt
  // holds its own retry function; the chain ends when it settles (no self-owning cycle past that).
  struct IntroAttempt {
    std::unordered_set<std::string> tried;
    /** Introducers dialed cold (not connected when picked). */
    size_t cold = 0;
    std::function<void()> try_next;
  };
  auto attempt = std::make_shared<IntroAttempt>();
  std::weak_ptr<IntroAttempt> weak = attempt;
  pp::amp::AmpStack* amp = MeshHostInternal::Amp(*m);
  pp::amp::AmpRuntime* runtime = amp ? &amp->Runtime() : nullptr;
  attempt->try_next = [this, weak, punch, runtime, target_peer_id, introducers = std::move(introducers), has_ep,
                       is_conn, link_only, on_done = std::move(on_done)]() {
    auto self = weak.lock();
    if (!self) {
      return;
    }
    auto intro = PickPunchIntroducer(introducers.contact_peer_ids, introducers.seed_peer_ids, target_peer_id, has_ep,
                                     is_conn, self->tried);
    if (intro && !is_conn(*intro) && self->cold >= kReachMaxColdDialsPerRound) {
      intro.reset(); // enough cold dials for one walk
    }
    if (!intro) {
      if (signaling_punch_) {
        log().info << "punch introducers exhausted — H012 signaling fallback target=" << logging::LogId(target_peer_id);
        // The consumer answers on its own thread: the walk's caller continues on the lane (#816).
        signaling_punch_(
            target_peer_id, punch->LocalCandidateAddrs(), [on_done, post_io = PostIo()](Roe<void> signaled) {
              auto finish = [on_done, signaled = std::move(signaled)]() {
                on_done(signaled ? WalkRoe()
                                 : WalkRoe(Failure::Of(Err::Failed,
                                                       detail::AppendFrom("punch walk: signaling punch failed",
                                                                          "signaling", signaled.error().message))));
              };
              if (post_io) {
                post_io(std::move(finish));
              } else {
                finish();
              }
            });
        return;
      }
      on_done(self->tried.empty() ? Failure::Of(Err::NoIntroducer, "no punch introducer")
                                  : Failure::Of(Err::IntroducersExhausted, "punch introducers exhausted"));
      return;
    }
    self->tried.insert(*intro);
    auto on_punched = [self, on_done](AmpPunchCoordinator::PunchRoe punched) {
      if (!punched && AnotherIntroducerMayHelp(punched.error().GetCode())) {
        self->try_next();
        return;
      }
      CompletePunch(on_done, std::move(punched));
    };
    if (link_only->contains(*intro)) {
      // Asked over the link taken now, which the punch keeps: one that goes first answers LinkFailed, and the walk
      // asks the next.
      const std::optional<pp::amp::LinkHandle> link =
          runtime ? runtime->ConnectedLinkFor(*intro) : std::optional<pp::amp::LinkHandle>{};
      if (!link) {
        self->try_next();
        return;
      }
      PunchOnLinkInternal::TryColdPunchOnLinkAsync(*punch, *intro, *link, target_peer_id, punch->LocalCandidateAddrs(),
                                                   std::move(on_punched), 2000);
      return;
    }
    if (!is_conn(*intro)) {
      ++self->cold;
    }
    punch->TryColdPunchAsync(*intro, target_peer_id, punch->LocalCandidateAddrs(), std::move(on_punched), 2000);
  };
  attempt->try_next();
}

void PunchIntroducerWalk::TryUpgradePunchAsync(const std::string& introducer_peer_key,
                                               const std::string& target_peer_id, Done on_done) {
  MeshHost* m = mesh();
  auto* punch = m ? MeshHostInternal::AmpPunch(*m) : nullptr;
  if (!punch || !punch->IsStarted()) {
    on_done(Failure::Of(Err::Unavailable, "amp punch unavailable"));
    return;
  }
  if (!MeshHostInternal::AllowsDirect(*m, target_peer_id)) {
    on_done(Failure::Of(Err::OutsideAudience, "punch walk: the target is outside the direct-connections audience"));
    return;
  }
  punch->TryUpgradePunchAsync(
      introducer_peer_key, target_peer_id, punch->LocalCandidateAddrs(),
      [on_done = std::move(on_done)](AmpPunchCoordinator::PunchRoe punched) {
        CompletePunch(on_done, std::move(punched));
      },
      2000);
}

} // namespace pp::mesh
