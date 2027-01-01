#pragma once

#include "mesh/shared/MinuteCounts.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace pp::mesh {

/**
 * How many punch offers this host takes as a target (docs/PEER_REACH.md § 4.2b). Each one it takes books the offer's
 * initiator in the dial book and starts a burst, until its session ends; past these, an offer is declined at once.
 *
 * - Per introducer (the peer the offer came through): 64 sessions at once and 256 offers a minute. The introducer is
 *   usually this host's one relay, so its numbers hold every initiator that reaches the host through it: about 150
 *   devices reaching one host within a minute (a phone coming online, or a node after a restart, sized on a few devices
 *   an account), and about 50 offers at once at a call's start, each with room.
 * - In all: 128 sessions at once (a small share of the dial book) and 1024 offers a minute (a host with many
 *   introducers: the window is the introducer's choice, so sessions at once alone do not hold the rate).
 */
inline constexpr size_t kPunchTargetSessionsPerIntroducer = 64;
inline constexpr size_t kPunchTargetOffersPerIntroducerPerMinute = 256;
inline constexpr size_t kPunchTargetSessions = 128;
inline constexpr size_t kPunchTargetOffersPerMinute = 1024;

/**
 * The punch target's admission: `Admit` counts an offer before anything is booked or dialled, and the `Slot` it returns
 * holds the session's place until the slot goes (the session's end, on any path). An introducer whose link went
 * (`DropIntroducer`) has its counts dropped: slots it held give nothing back after that. Thread-safe.
 */
class PunchTargetAdmission {
public:
  using Clock = std::chrono::steady_clock;

  /** A session's place; given back when the last holder lets it go. */
  class Slot {
  public:
    ~Slot();
    Slot(const Slot&) = delete;
    Slot& operator=(const Slot&) = delete;

  private:
    friend class PunchTargetAdmission;
    struct State;
    Slot(std::weak_ptr<State> state, std::string introducer, uint64_t generation)
        : state_(std::move(state)), introducer_(std::move(introducer)), generation_(generation) {}
    std::weak_ptr<State> state_;
    std::string introducer_;
    uint64_t generation_;
  };

  PunchTargetAdmission();

  /** A place for one more session from `introducer`, or null (declined: a cap is reached). */
  std::shared_ptr<Slot> Admit(const std::string& introducer, Clock::time_point now = Clock::now());
  /** `introducer`'s link went: its sessions and its minute are forgotten. */
  void DropIntroducer(const std::string& introducer);
  size_t Sessions() const;
  size_t SessionsFrom(const std::string& introducer) const;

private:
  std::shared_ptr<Slot::State> state_;
};

} // namespace pp::mesh
