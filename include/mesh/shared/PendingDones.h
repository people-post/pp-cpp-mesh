#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pp::mesh {

/**
 * The callbacks an object took and has not answered yet, so each is answered exactly once (v11.4.1): by the work it
 * asked for, or by the object's stop (`CloseAndAnswer`) — never dropped with a post a stop invalidated, a lane that
 * stopped draining, or a lookup that never came back. The mesh's rule for every callback it takes.
 *
 * `Hold` takes a callback while open (else it is answered at once, on the caller); the work answers through its
 * `Pending` (any thread); the first answer wins and later ones do nothing. A pending callback outlives the registry
 * safely. Never answers under its lock.
 */
template <typename Done>
class PendingDones {
  struct State;

public:
  /** One held callback: answered once, by whoever answers first. */
  class Pending {
  public:
    Pending(Done done, std::weak_ptr<State> state) : done_(std::move(done)), state_(std::move(state)) {}
    Pending(const Pending&) = delete;
    Pending& operator=(const Pending&) = delete;

    /** Answer it with `args` (any thread). False when it was answered already. */
    template <typename... Args>
    bool Answer(Args&&... args) {
      if (answered_.exchange(true, std::memory_order_acq_rel)) {
        return false;
      }
      if (auto state = state_.lock()) {
        std::lock_guard lock(state->mu);
        state->held.erase(this);
      }
      Done done = std::move(done_);
      done_ = nullptr;
      if (done) {
        done(std::forward<Args>(args)...);
      }
      return true;
    }
    bool Answered() const { return answered_.load(std::memory_order_acquire); }

  private:
    friend class PendingDones;
    std::atomic<bool> answered_{false};
    Done done_;
    const std::weak_ptr<State> state_;
  };
  using PendingPtr = std::shared_ptr<Pending>;
  /** How a stop answers a callback still pending (or one taken while closed). */
  using Refuse = std::function<void(Done&)>;

  /** Take callbacks (a start). */
  void Open() {
    std::lock_guard lock(state_->mu);
    state_->open = true;
  }
  bool IsOpen() const {
    std::lock_guard lock(state_->mu);
    return state_->open;
  }

  /**
   * Hold `done` until it is answered. Closed: `refuse(done)` at once, on the caller, and null. A null `done` is held
   * too (answering it does nothing), so the caller's path need not branch.
   */
  PendingPtr Hold(Done done, const Refuse& refuse) {
    {
      std::lock_guard lock(state_->mu);
      if (state_->open) {
        auto pending = std::make_shared<Pending>(std::move(done), state_);
        state_->held.emplace(pending.get(), pending);
        return pending;
      }
    }
    if (done) {
      refuse(done);
    }
    return nullptr;
  }

  /**
   * Take no more (a stop: Hold refuses from now on), and answer each callback still pending with `refuse`, on the
   * caller. Those answered meanwhile by their work are not answered again. Idempotent.
   */
  void CloseAndAnswer(const Refuse& refuse) { AnswerPending(refuse, /*close=*/true); }
  /**
   * Answer each callback pending now with `refuse`, on the caller, and go on taking new ones (a wiring invalidated: a
   * later call answers by itself).
   */
  void AnswerAll(const Refuse& refuse) { AnswerPending(refuse, /*close=*/false); }

  /** Callbacks pending now. */
  size_t Count() const {
    std::lock_guard lock(state_->mu);
    return state_->held.size();
  }

private:
  void AnswerPending(const Refuse& refuse, const bool close) {
    std::vector<PendingPtr> left;
    {
      std::lock_guard lock(state_->mu);
      if (close) {
        state_->open = false;
      }
      left.reserve(state_->held.size());
      for (auto& [_, pending] : state_->held) {
        left.push_back(std::move(pending));
      }
      state_->held.clear();
    }
    for (const PendingPtr& pending : left) {
      if (pending->answered_.exchange(true, std::memory_order_acq_rel)) {
        continue;
      }
      Done done = std::move(pending->done_);
      pending->done_ = nullptr;
      if (done) {
        refuse(done);
      }
    }
  }

  struct State {
    mutable std::mutex mu;
    bool open = false;
    std::unordered_map<const Pending*, PendingPtr> held;
  };
  const std::shared_ptr<State> state_ = std::make_shared<State>();
};

} // namespace pp::mesh
