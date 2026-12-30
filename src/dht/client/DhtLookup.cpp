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
                              const Limits limits, Ask ask, SkipAt skip, Done done, DhtLookupReserve reserve) {
  auto lookup = std::make_shared<DhtLookup>(target_peer_id, limits, std::move(ask), Skip{}, std::move(done));
  lookup->skip_ = std::move(skip);
  if (limits.stop_at_record) {
    lookup->reserve_ = std::move(reserve); // a walk to the k closest looks for no record: it draws none
  }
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

bool DhtLookup::SlowLocked(const Entry& entry, const int64_t now_ms) {
  return entry.state == State::Asking && now_ms - entry.asked_at_ms >= kSlowAskMs;
}

bool DhtLookup::GaveNoAnswerLocked(const Entry& entry, const int64_t now_ms) {
  return entry.state == State::Failed || (entry.state == State::Fresh && entry.candidate.after_failure) ||
         SlowLocked(entry, now_ms);
}

void DhtLookup::DrawReserveLocked(const int64_t now_ms, size_t& open, std::vector<DhtLookupCandidate>& to_ask) {
  if (reserve_next_ >= reserve_.entries.size() || reserve_drawn_ >= limits_.alpha) {
    return;
  }
  // One entry for each near peer that gave no answer: those passed over at seeding, and each asked one that failed or
  // is slow. Every peer asked is at or nearer than the farthest asked, so all of them count; each one once, whatever
  // it went through (slow, then failed). At most alpha in all.
  size_t no_answer = reserve_.passed_over;
  for (const Entry& entry : shortlist_) {
    no_answer += GaveNoAnswerLocked(entry, now_ms) ? 1 : 0;
  }
  const size_t due = std::min(no_answer, limits_.alpha);
  while (reserve_drawn_ < due && reserve_next_ < reserve_.entries.size() && open < limits_.alpha &&
         asked_ < limits_.max_asks) {
    DhtLookupCandidate& candidate = reserve_.entries[reserve_next_++];
    const std::string key = candidate.peer_key;
    if (!seen_.contains(key)) {
      AddLocked(std::move(candidate)); // a hint that named it already keeps its own address
    }
    const auto it =
        std::find_if(shortlist_.begin(), shortlist_.end(), [&](const Entry& e) { return e.candidate.peer_key == key; });
    if (it == shortlist_.end() || it->state != State::Fresh || it->candidate.after_failure) {
      continue; // asked already (a hint named it): the next one takes its turn
    }
    it->state = State::Asking;
    it->asked_at_ms = now_ms;
    ++inflight_;
    ++open;
    ++asked_;
    ++reserve_drawn_;
    to_ask.push_back(it->candidate);
  }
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
    const int64_t now_ms = limits_.clocks.SteadyMs();
    // The asks in flight that are not slow: held to alpha. A slow one keeps no slot, so the next goes beside it.
    size_t open = 0;
    for (const Entry& entry : shortlist_) {
      open += entry.state == State::Asking && !SlowLocked(entry, now_ms) ? 1 : 0;
    }
    const auto send = [&](Entry& entry) {
      entry.state = State::Asking;
      entry.asked_at_ms = now_ms;
      ++inflight_;
      ++open;
      to_ask.push_back(entry.candidate);
    };
    if (!StopIssuingLocked()) {
      // The k closest that have not failed and are not slow, a peer due to be asked again not among them (it takes no
      // one's place); ask the fresh ones, closest first. Then, with the slots left, the peers due to be asked again.
      const auto due_again = [](const Entry& e) { return e.state == State::Fresh && e.candidate.after_failure; };
      size_t considered = 0;
      bool window_left = false; // a fresh one among the k closest, not asked yet
      for (size_t i = 0; i < shortlist_.size() && considered < limits_.k; ++i) {
        Entry& entry = shortlist_[i];
        if (entry.state == State::Failed || entry.state == State::NotAsked || due_again(entry) ||
            SlowLocked(entry, now_ms)) {
          continue;
        }
        ++considered;
        if (entry.state != State::Fresh) {
          continue;
        }
        if (open >= limits_.alpha || asked_ >= limits_.max_asks) {
          window_left = true;
          continue;
        }
        send(entry);
        ++asked_;
      }
      for (Entry& entry : shortlist_) {
        if (open >= limits_.alpha) {
          break;
        }
        if (due_again(entry)) {
          send(entry);
          ++asked_again_;
        }
      }
      if (!window_left) {
        DrawReserveLocked(now_ms, open, to_ask);
      }
    }
    // With a record, the walk asks nobody new: it ends once the asks not slow settle (a slow one is let go).
    const bool record_held = limits_.stop_at_record && (best_self_ || best_other_);
    if (to_ask.empty() && (inflight_ == 0 || (record_held && open == 0))) {
      finished_ = finish = true;
      outcome.record = best_self_ ? best_self_ : best_other_;
      if (!outcome.record && best_no_way_) {
        outcome.record = best_no_way_;
        outcome.no_way_here = true;
      }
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
        if (entry.state == State::Failed) {
          outcome.failed.push_back(entry.candidate.peer_key);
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
  if (to_ask.empty()) {
    return;
  }
  auto self = shared_from_this();
  if (limits_.post_after) {
    // Looked at again when these turn slow: the next may then be asked beside them.
    limits_.post_after(std::chrono::milliseconds(kSlowAskMs), [weak = std::weak_ptr<DhtLookup>(self)] {
      if (const auto lookup = weak.lock()) {
        lookup->Pump();
      }
    });
  }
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
        const int64_t seq = answer->record->seq;
        if (answer->no_way_here) {
          // Kept, and ends nothing: the walk asks on for a record that gives a way. A record older than the newest
          // the walk has seen gives no way, whatever it names (its subject has said otherwise since): one with a way
          // held that is older than this is dropped, so this is the outcome and the walk asks on. A self answer stays
          // first at any seq.
          newest_no_way_seq_ = std::max(newest_no_way_seq_.value_or(seq), seq);
          if (best_other_ && best_other_->seq < seq) {
            best_other_.reset();
          }
          const bool self = answer->self_answer;
          if (!best_no_way_ || (self && !best_no_way_self_) || (self == best_no_way_self_ && seq > best_no_way_->seq)) {
            best_no_way_ = std::move(answer->record);
            best_no_way_self_ = self;
          }
        } else if (answer->self_answer || !newest_no_way_seq_ || seq >= *newest_no_way_seq_) {
          // With a way, and not older than a record with no way seen (an older one is not taken: it ends nothing and
          // is not the outcome).
          std::optional<PeerRoutingRecord>& slot = answer->self_answer ? best_self_ : best_other_;
          if (!slot || seq > slot->seq) {
            slot = std::move(answer->record);
          }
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
