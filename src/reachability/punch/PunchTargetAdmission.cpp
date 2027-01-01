#include "mesh/reachability/PunchTargetAdmission.h"

namespace pp::mesh {

struct PunchTargetAdmission::Slot::State {
  mutable std::mutex mu;
  /** Sessions at once, per introducer (none: no entry). */
  std::unordered_map<std::string, size_t> introducers;
  size_t sessions = 0;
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
  if (it == state->introducers.end()) {
    return;
  }
  --it->second;
  --state->sessions;
  if (it->second == 0) {
    state->introducers.erase(it);
  }
}

PunchTargetAdmission::PunchTargetAdmission() : state_(std::make_shared<Slot::State>()) {}

std::shared_ptr<PunchTargetAdmission::Slot> PunchTargetAdmission::Admit(const std::string& introducer,
                                                                        const Clock::time_point now) {
  std::lock_guard lock(state_->mu);
  const auto it = state_->introducers.find(introducer);
  const size_t from = it == state_->introducers.end() ? 0 : it->second;
  if (from >= kPunchTargetSessionsPerIntroducer || state_->sessions >= kPunchTargetSessions ||
      !state_->offers_from.Allows(introducer, kPunchTargetOffersPerIntroducerPerMinute, now) ||
      !state_->offers.Allows("", kPunchTargetOffersPerMinute, now)) {
    return nullptr;
  }
  state_->offers_from.Note(introducer, now);
  state_->offers.Note("", now);
  ++state_->introducers[introducer];
  ++state_->sessions;
  return std::shared_ptr<Slot>(new Slot(state_, introducer));
}

size_t PunchTargetAdmission::Sessions() const {
  std::lock_guard lock(state_->mu);
  return state_->sessions;
}

size_t PunchTargetAdmission::SessionsFrom(const std::string& introducer) const {
  std::lock_guard lock(state_->mu);
  const auto it = state_->introducers.find(introducer);
  return it == state_->introducers.end() ? 0 : it->second;
}

} // namespace pp::mesh
