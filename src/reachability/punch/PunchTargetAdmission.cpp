#include "mesh/reachability/PunchTargetAdmission.h"

namespace pp::mesh {

struct PunchTargetAdmission::Slot::State {
  struct Introducer {
    size_t sessions = 0;
    uint64_t generation = 0;
  };
  mutable std::mutex mu;
  std::unordered_map<std::string, Introducer> introducers;
  size_t sessions = 0;
  uint64_t next_generation = 1;
  MinuteCounts offers_from{kPunchTargetSessions * 8};
  MinuteCounts offers{1};
};

PunchTargetAdmission::Slot::~Slot() {
  const std::shared_ptr<State> state = state_.lock();
  if (!state) {
    return;
  }
  std::lock_guard lock(state->mu);
  const auto it = state->introducers.find(introducer_);
  if (it == state->introducers.end() || it->second.generation != generation_) {
    return; // its link went: dropped with it
  }
  --it->second.sessions;
  --state->sessions;
  if (it->second.sessions == 0) {
    state->introducers.erase(it);
  }
}

PunchTargetAdmission::PunchTargetAdmission() : state_(std::make_shared<Slot::State>()) {}

std::shared_ptr<PunchTargetAdmission::Slot> PunchTargetAdmission::Admit(const std::string& introducer,
                                                                        const Clock::time_point now) {
  std::lock_guard lock(state_->mu);
  const auto it = state_->introducers.find(introducer);
  const size_t from = it == state_->introducers.end() ? 0 : it->second.sessions;
  if (from >= kPunchTargetSessionsPerIntroducer || state_->sessions >= kPunchTargetSessions ||
      !state_->offers_from.Allows(introducer, kPunchTargetOffersPerIntroducerPerMinute, now) ||
      !state_->offers.Allows("", kPunchTargetOffersPerMinute, now)) {
    return nullptr;
  }
  state_->offers_from.Note(introducer, now);
  state_->offers.Note("", now);
  Slot::State::Introducer& entry = state_->introducers[introducer];
  if (entry.sessions == 0) {
    entry.generation = state_->next_generation++;
  }
  ++entry.sessions;
  ++state_->sessions;
  return std::shared_ptr<Slot>(new Slot(state_, introducer, entry.generation));
}

void PunchTargetAdmission::DropIntroducer(const std::string& introducer) {
  std::lock_guard lock(state_->mu);
  state_->offers_from.Forget(introducer);
  const auto it = state_->introducers.find(introducer);
  if (it == state_->introducers.end()) {
    return;
  }
  state_->sessions -= it->second.sessions;
  state_->introducers.erase(it);
}

size_t PunchTargetAdmission::Sessions() const {
  std::lock_guard lock(state_->mu);
  return state_->sessions;
}

size_t PunchTargetAdmission::SessionsFrom(const std::string& introducer) const {
  std::lock_guard lock(state_->mu);
  const auto it = state_->introducers.find(introducer);
  return it == state_->introducers.end() ? 0 : it->second.sessions;
}

} // namespace pp::mesh
