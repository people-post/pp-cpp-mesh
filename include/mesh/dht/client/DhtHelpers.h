#pragma once

#include "mesh/dht/DhtClocks.h"
#include "mesh/dht/DhtTypes.h"

#include "crypto/Hmac.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pp::mesh {

/**
 * What a helped lookup keeps about its helpers (docs/DHT.md § 8.4): the order it asks them in, a target's shift after
 * a `NotFound` (`ByTarget`), and the helpers held after `rate_limited`. Transport-free. Thread-safe.
 */
class DhtHelpers {
public:
  explicit DhtHelpers(DhtClocks clocks = {});

  /**
   * The order asked for and its secret. `ByTarget` with an empty secret draws one, once: it lasts while this object
   * does, and a later Configure with none keeps it. A secret shorter than kHelperOrderSecretLeastBytes refuses
   * `ByTarget`: the order in force is `InTurn`. Returns the order in force.
   */
  DhtHelperOrder Configure(DhtHelperOrder order, std::span<const uint8_t> secret);
  DhtHelperOrder Order() const;

  /**
   * The helpers in the order a lookup of `target` asks them, each once (a helper listed twice is asked once). `InTurn`:
   * starting at the next in turn (each call moves the turn on). `ByTarget`: ranked by a keyed hash of the target and
   * the helper, then moved on by the target's shift.
   */
  std::vector<std::string> OrderFor(const std::string& target, const std::vector<std::string>& helpers);
  /**
   * The place in `order` of the next helper to ask, from `from` on, when `asked` were asked already: none once
   * kHelpersAskedPerLookup were asked, or past kHelpersLookedAtPerLookup places (asked or `skipped`), or at the end.
   */
  static std::optional<size_t> NextToAsk(const std::vector<std::string>& order, size_t from, size_t asked,
                                         const std::function<bool(const std::string&)>& skipped);
  /**
   * A helped `NotFound` for `target`: under `ByTarget`, its next lookup starts one further on, at most
   * kHelpersAskedPerLookup − 1 places, then at its first again: a target missed again and again goes to its first
   * three helpers by misses alone.
   */
  void NoteNotFound(const std::string& target);
  /** How far `target`'s order is moved on now (0 when none is kept). */
  size_t ShiftOf(const std::string& target);

  /** `retry_after_ms` as given (nullopt: absent or not a whole number), taken within the bounds (§ 8.4). */
  static int64_t RetryAfterMs(std::optional<int64_t> given);
  /** `helper` answered `rate_limited`: asked nothing for RetryAfterMs(given). */
  void Hold(const std::string& helper, std::optional<int64_t> retry_after_ms);
  bool Held(const std::string& helper);
  size_t HeldCount();

private:
  struct Shift {
    size_t by = 0;
    int64_t until_ms = 0;
  };
  void SweepLocked(int64_t now_ms);

  DhtClocks clocks_;
  mutable std::mutex mu_;
  DhtHelperOrder order_ = DhtHelperOrder::InTurn;
  /** Keyed by the secret given, or by one drawn (`drawn_`); none until ByTarget is asked for. */
  std::optional<crypto::HmacSha256> keyed_;
  bool drawn_ = false;
  size_t turn_ = 0;
  std::unordered_map<std::string, Shift> shifts_;
  std::unordered_map<std::string, int64_t> held_until_ms_;
};

/**
 * One helped lookup's way down its order of the helpers (docs/DHT.md § 8.4): which helper is asked now, whether it is
 * asked once more after `unfinished`, and which count as asked. A helper counts once, from the first ask of it that
 * reached it; an ask refused here reached nobody. Transport-free; one lookup's, on one thread.
 */
class DhtHelpedRound {
public:
  explicit DhtHelpedRound(std::vector<std::string> order) : order_(std::move(order)) {}

  /** The next helper to ask, from the place after the last one asked, skipping `skipped`: none within the bounds. */
  std::optional<std::string> Next(const std::function<bool(const std::string&)>& skipped);
  /** The ask of the helper asked now got an answer or a failure from it (not one refused here). */
  void Reached();
  /** That helper answered `unfinished`: true when it is to be asked once more (the first time only). */
  bool AskAgain();
  /** The lookup passes on from the helper asked now. */
  void PassOn();
  /** Helpers that counted as asked. */
  size_t Asked() const { return reached_.size(); }
  bool Empty() const { return order_.empty(); }

private:
  std::vector<std::string> order_;
  /** The place asked now (or the next to look at when none is). */
  size_t at_ = 0;
  bool asking_ = false;
  bool asked_again_ = false;
  std::unordered_set<std::string> reached_;
};

} // namespace pp::mesh
