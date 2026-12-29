#pragma once

#include "amp/link/LinkIdentity.h"
#include "mesh/dht/DhtClocks.h"
#include "mesh/dht/DhtTypes.h"

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>

namespace pp::mesh {

/**
 * The help limits (docs/DHT.md § 8.3): whether a walk for an asker may start now, and a slot for it until it ends.
 * Per helper (walks in flight, begun a minute); strangers together, a share of that; strangers from one network, in
 * flight, a share of the strangers'; and per asker. A refusal says which limit, and how long until every limit that
 * refused it has room (`retry_after_ms`, at least 1 ms): a walk in flight ends by its deadline at the latest. Only
 * admitted walks leave an entry, so what it keeps is bounded by the limits. Thread-safe; steady time is the clock it is
 * handed.
 */
class DhtHelpLimiter {
public:
  enum class Limit { Helper, Strangers, Network, Asker };
  /** A limit the operator set to 0 refuses with the longest wait an asker takes (docs/DHT.md § 8.4's 300 s). */
  static constexpr int64_t kClosedLimitRetryMs = 300 * 1000;
  struct Ask {
    std::string asker;
    /** Its network: `NetworkOfLink`'s key. Empty (none known): every such stranger shares one network. */
    std::string network;
    DhtHelpPriority priority = DhtHelpPriority::Stranger;
  };
  struct Admission {
    bool admitted = false;
    /** Admitted: the slot, for Release. */
    uint64_t slot = 0;
    /** Refused: by which limit, and when the asker's ask could next be taken. */
    Limit refused_by = Limit::Helper;
    int64_t retry_after_ms = 0;
  };

  explicit DhtHelpLimiter(DhtHelpLimits limits = {}, DhtClocks clocks = {});

  /** New limits; each is held within the one above it (a share larger than its pool is cut to the pool). */
  void Configure(DhtHelpLimits limits);
  DhtHelpLimits Limits() const;

  /** Admit a walk for `ask`, or say which limit refuses it. The asker's own limits are checked first. */
  Admission Admit(const Ask& ask);
  /** The walk in `slot` ended (answered, missed, or its deadline passed). Unknown slots: nothing. */
  void Release(uint64_t slot);

  /** Every walk and window dropped: the server started again, and walks from before answer nobody. */
  void Clear();
  /** Walks in flight now. */
  size_t InFlight() const;
  /** Askers and networks with an entry (tests: those with nothing left are dropped). */
  size_t Tracked() const;

private:
  struct Walk {
    std::string asker;
    std::string network; // a stranger's; empty for a known asker's
    bool stranger = false;
    int64_t started_ms = 0;
  };
  struct Asker {
    size_t in_flight = 0;
    std::deque<int64_t> begun; // in the last minute
  };

  static constexpr int64_t kMinuteMs = 60 * 1000;
  static void PruneLocked(std::deque<int64_t>& begun, int64_t now_ms);
  /** How long until a walk in flight that `counts` ends, by its deadline at the latest. */
  template <typename Counts>
  int64_t UntilOneEndsLocked(int64_t now_ms, Counts counts) const;
  static int64_t UntilWindowFrees(const std::deque<int64_t>& begun, int64_t now_ms);
  void SweepLocked(int64_t now_ms);

  DhtClocks clocks_;
  mutable std::mutex mutex_;
  DhtHelpLimits limits_;
  uint64_t next_slot_ = 1;
  std::unordered_map<uint64_t, Walk> walks_;
  std::deque<int64_t> begun_;           // the helper's, in the last minute
  std::deque<int64_t> strangers_begun_; // strangers', in the last minute
  size_t strangers_in_flight_ = 0;
  std::unordered_map<std::string, Asker> askers_;
  std::unordered_map<std::string, size_t> networks_in_flight_; // strangers'
  size_t admits_since_sweep_ = 0;
};

/**
 * An asker's network for the help limits (docs/DHT.md § 8.3): the IPv4 /24 or IPv6 /48 ("ip4:203.0.113",
 * "ip6:2001:db8:1") of its link's remote address when the link is direct or punched, and of the far side of the direct
 * link under it when the link runs over a carrier (`carrier_remote`): an address of a link this host holds, never a
 * PeerId the asker could choose. Empty when neither is known (the carrying link is gone).
 */
std::string NetworkOfLink(const pp::amp::LinkSnapshotEx& link);

} // namespace pp::mesh
