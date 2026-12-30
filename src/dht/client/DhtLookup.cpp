#include "mesh/dht/client/DhtLookup.h"

#include <algorithm>

namespace pp::mesh {

void DhtLookup::Run(const std::string& target_peer_id, std::vector<DhtLookupCandidate> seeds, const Limits limits,
                    Ask ask, Skip skip, Done done) {
  SkipAt skip_at;
  if (skip) {
    skip_at = [skip = std::move(skip)](const std::string& peer_id, const std::string&) { return skip(peer_id); };
  }
  RunSkippingAt(target_peer_id, std::move(seeds), limits, std::move(ask), std::move(skip_at), std::move(done));
}

void DhtLookup::RunSkippingAt(const std::string& target_peer_id, std::vector<DhtLookupCandidate> seeds,
                              const Limits limits, Ask ask, SkipAt skip, Done done) {
  auto lookup = std::make_shared<DhtLookup>(target_peer_id, limits, std::move(ask), Skip{}, std::move(done));
  lookup->skip_ = std::move(skip);
  {
    std::lock_guard lock(lookup->mutex_);
    for (DhtLookupCandidate& seed : seeds) {
      lookup->AddLocked(std::move(seed));
    }
  }
  lookup->Pump();
}

DhtLookup::DhtLookup(const std::string& target_peer_id, const Limits limits, Ask ask, Skip skip, Done done)
    : target_key_(DhtKeyOfPeerId(target_peer_id)),
      limits_(limits),
      ask_(std::move(ask)),
      done_(std::move(done)),
      deadline_ms_(0) {
  if (skip) {
    skip_ = [skip = std::move(skip)](const std::string& peer_id, const std::string&) { return skip(peer_id); };
  }
  deadline_ms_ = limits_.clocks.SteadyMs() + limits_.budget.count();
  limits_.alpha = std::max<size_t>(limits_.alpha, 1);
  limits_.k = std::max<size_t>(limits_.k, 1);
}

void DhtLookup::AddLocked(DhtLookupCandidate candidate, const std::string& from) {
  if (candidate.peer_key.empty()) {
    return;
  }
  if (seen_.contains(candidate.peer_key)) {
    // A peer hinted at an address it was not asked at: it may have moved there (its table entry, or an older hint,
    // still names where it was). Kept; if its ask fails (or failed), it is asked there. A hint often arrives while
    // the ask at the old address is still waiting on its dial.
    const auto it = std::find_if(shortlist_.begin(), shortlist_.end(),
                                 [&](const Entry& e) { return e.candidate.peer_key == candidate.peer_key; });
    if (it == shortlist_.end() || it->state == State::Answered || it->state == State::NotAsked ||
        candidate.hint_addr.empty() ||
        std::find(it->addresses.begin(), it->addresses.end(), candidate.hint_addr) != it->addresses.end() ||
        (!from.empty() && std::find(it->hinted_by.begin(), it->hinted_by.end(), from) != it->hinted_by.end())) {
      return;
    }
    const auto kept = std::find_if(it->hinted.begin(), it->hinted.end(),
                                   [&](const Entry::Hinted& h) { return h.address == candidate.hint_addr; });
    if (kept != it->hinted.end()) {
      ++kept->named_by;
    } else if (it->hinted.size() < kHintedPerPeer) {
      it->hinted.push_back(Entry::Hinted{std::move(candidate.hint_addr), 1});
    } else {
      return; // full: dropped
    }
    if (!from.empty()) {
      it->hinted_by.push_back(from);
    }
    RetryIfDueLocked(*it);
    return;
  }
  seen_.insert(candidate.peer_key);
  if (!candidate.key) {
    candidate.key = DhtKeyOfPeerId(candidate.peer_key);
  }
  // Keyed entries by distance to the target; unkeyed ones after them, in arrival order.
  auto before = [&](const Entry& e) {
    if (!candidate.key || !target_key_) {
      return true;
    }
    return e.candidate.key && !DhtCloser(*target_key_, *candidate.key, *e.candidate.key);
  };
  auto at = std::find_if_not(shortlist_.begin(), shortlist_.end(), before);
  Entry entry{std::move(candidate)};
  if (!entry.candidate.hint_addr.empty()) {
    entry.addresses.push_back(entry.candidate.hint_addr);
  }
  if (!from.empty()) {
    entry.hinted_by.push_back(from); // its first address is this server's one name for it
  }
  shortlist_.insert(at, std::move(entry));
}

void DhtLookup::RetryIfDueLocked(Entry& entry) {
  if (entry.state != State::Failed || entry.hinted.empty() || retries_ >= kRetriesPerLookup) {
    return;
  }
  ++retries_;
  // The address the most servers named; the earliest on a tie (max_element keeps the first of equals).
  const auto best =
      std::max_element(entry.hinted.begin(), entry.hinted.end(),
                       [](const Entry::Hinted& a, const Entry::Hinted& b) { return a.named_by < b.named_by; });
  entry.candidate.hint_addr = best->address;
  entry.hinted.erase(best);
  entry.addresses.push_back(entry.candidate.hint_addr);
  entry.candidate.after_failure = true;
  entry.state = State::Fresh;
}

bool DhtLookup::StopIssuingLocked() const {
  // max_asks holds first asks only (Pump): a retry already due still goes.
  return finished_ || (limits_.stop_at_record && (best_self_ || best_other_)) ||
         limits_.clocks.SteadyMs() >= deadline_ms_;
}

void DhtLookup::Pump() {
  std::vector<DhtLookupCandidate> to_ask;
  bool finish = false;
  Outcome outcome;
  {
    std::lock_guard lock(mutex_);
    if (finished_) {
      return;
    }
    if (!StopIssuingLocked()) {
      // The k closest that have not failed, a peer due to be asked again not among them (it takes no one's place);
      // ask the fresh ones, closest first. Then, with the slots left, the peers due to be asked again.
      const auto due_again = [](const Entry& e) { return e.state == State::Fresh && e.candidate.after_failure; };
      size_t considered = 0;
      for (size_t i = 0; i < shortlist_.size() && considered < limits_.k; ++i) {
        Entry& entry = shortlist_[i];
        if (entry.state == State::Failed || entry.state == State::NotAsked || due_again(entry)) {
          continue;
        }
        ++considered;
        if (entry.state != State::Fresh || inflight_ >= limits_.alpha || asked_ >= limits_.max_asks) {
          continue;
        }
        entry.state = State::Asking;
        ++inflight_;
        ++asked_;
        to_ask.push_back(entry.candidate);
      }
      for (Entry& entry : shortlist_) {
        if (inflight_ >= limits_.alpha) {
          break;
        }
        if (due_again(entry)) {
          entry.state = State::Asking;
          ++inflight_;
          ++asked_again_;
          to_ask.push_back(entry.candidate);
        }
      }
    }
    if (to_ask.empty() && inflight_ == 0) {
      finished_ = finish = true;
      outcome.record = best_self_ ? best_self_ : best_other_;
      outcome.asked = asked_ + asked_again_;
      outcome.answered = answered_;
      outcome.not_asked = not_asked_;
      // The k closest the walk ended on are those that have not failed, as Pump counts them: a peer not asked among
      // them, behind any number that failed, is a place the walk did not look.
      size_t considered = 0;
      for (size_t i = 0; i < shortlist_.size() && considered < limits_.k; ++i) {
        if (shortlist_[i].state == State::Failed) {
          continue;
        }
        ++considered;
        outcome.not_looked = outcome.not_looked || shortlist_[i].state == State::NotAsked;
      }
      for (const Entry& entry : shortlist_) {
        if (entry.state == State::Answered && outcome.closest.size() < limits_.k) {
          outcome.closest.push_back(entry.candidate.peer_key);
        }
      }
    }
  }
  if (finish) {
    if (done_) {
      done_(std::move(outcome));
    }
    return;
  }
  auto self = shared_from_this();
  for (const DhtLookupCandidate& candidate : to_ask) {
    ask_(candidate, [self, key = candidate.peer_key](DhtLookupReply reply) { self->OnAnswer(key, std::move(reply)); });
  }
}

void DhtLookup::OnAnswer(const std::string& peer_key, DhtLookupReply reply) {
  std::optional<DhtLookupAnswer>& answer = reply.answer;
  {
    std::lock_guard lock(mutex_);
    // Entries shift as hints arrive: find ours by key.
    const auto it = std::find_if(shortlist_.begin(), shortlist_.end(),
                                 [&](const Entry& e) { return e.candidate.peer_key == peer_key; });
    if (it != shortlist_.end() && it->state == State::Asking) {
      it->state = answer ? State::Answered : reply.not_asked ? State::NotAsked : State::Failed;
      if (answer || reply.not_asked) {
        it->hinted.clear(); // a peer never asked spends no retry: nothing says it moved
      } else {
        RetryIfDueLocked(*it);
      }
    }
    if (reply.not_asked && !answer) {
      ++not_asked_;
    }
    if (inflight_ > 0) {
      --inflight_;
    }
    if (answer) {
      ++answered_;
      if (answer->record && (!limits_.seq_floor || answer->record->seq > *limits_.seq_floor)) {
        std::optional<PeerRoutingRecord>& slot = answer->self_answer ? best_self_ : best_other_;
        if (!slot || answer->record->seq > slot->seq) {
          slot = std::move(answer->record);
        }
      }
      if (limits_.follow_hints) {
        for (DhtCloserPeer& hint : answer->closer) {
          if (skip_ && skip_(hint.peer_id, hint.multiaddr)) {
            continue;
          }
          AddLocked(DhtLookupCandidate{hint.peer_id, std::nullopt, std::move(hint.multiaddr)}, peer_key);
        }
      }
    }
  }
  Pump();
}

} // namespace pp::mesh
