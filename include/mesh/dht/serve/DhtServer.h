#pragma once

#include "mesh/dht/DhtClocks.h"

#include "amp/link/AmpRuntime.h"
#include "mesh/dht/DhtRateLimiter.h"
#include "mesh/dht/DhtRecordStore.h"
#include "mesh/dht/DhtRoutingTable.h"
#include "mesh/dht/DhtTypes.h"
#include <chrono>
#include <cstdint>
#include <optional>
#include <functional>
#include <memory>
#include <string>

namespace pp::mesh {

/**
 * Serving side of the Amp mesh DHT (`/pp-mesh/dht/1.0.0`): answers `ping`, `find_peer` from the
 * shared record store and accepts signed self `store`s (the record must be the sender's own,
 * unexpired, not a seq regression), rate limited per remote peer.
 *
 * `find_peer` also offers up to `kDhtCloserPeers` contacts from the routing table closest to the
 * target (never the asker). A peer whose `store` is accepted participates: `note_heard` gets it
 * with the link the store came over and its record (docs/DHT.md § 4.2 admission).
 *
 * Helping (`help`, taking part; docs/DHT.md § 8.2): a `find_peer` with `walk` that the store cannot answer is answered
 * from what a walk for the same asker found or missed, else within the help limits (§ 8.3) by a walk for that asker
 * (`HelpWalks`), answered when it ends or at its deadline, 8 s from the ask's arrival, whichever comes first. The
 * walk's slot is held until then; asks still open at the deadline settle on their own, and what they find is kept for
 * that asker. The deadline's answer says `unfinished`. While such a walk settles, one more ask from its asker for its
 * target waits for it (to its own deadline), and any other is answered `unfinished` at once. The server's channels are
 * bound with a 12 s read timeout, so that answer leaves before they reset.
 */
class DhtServer {
public:
  using WorkerPost = std::function<void(std::function<void()>)>;
  /**
   * A participant was heard from: its store, of `record` (its own, accepted), came over `link`
   * (DhtClient::NoteHeard's link form).
   */
  using NoteHeardOnLink =
      std::function<void(const std::string& peer_id, pp::amp::LinkHandle link, const PeerRoutingRecord& record)>;
  /**
   * The address-only form, until the next major: (peer_id, its record's dial address), an address the peer states
   * (DhtClient::NoteHeard's address-only form). The mesh builds its server with NoteHeardOnLink.
   */
  using NoteHeard = std::function<void(const std::string& peer_id, const std::string& dial_addr)>;

  /** What the server asks of the client to help (set before Start): DhtClient's HeldForAsker and WalkForAsker. */
  struct HelpHeld {
    /** Empty: a miss walked for this asker, still in its negative cache. */
    std::optional<PeerRoutingRecord> record;
  };
  /** How a walk for an asker ended. */
  struct HelpWalked {
    std::optional<PeerRoutingRecord> record;
    /** Found, or someone answered and nobody had it. False: nobody could be asked or nobody answered. */
    bool walked = false;
  };
  struct HelpWalks {
    /** What a walk for `asker` found for `target` or missed lately; nothing walked for it: nullopt. */
    std::function<std::optional<HelpHeld>(const std::string& asker, const std::string& target)> held;
    /** One walk for `asker`, asking for `budget`; `done` exactly once, on any thread. */
    std::function<void(const std::string& asker, const std::string& target, std::chrono::milliseconds budget,
                       std::function<void(HelpWalked)> done)>
        walk;
  };

  struct Stats {
    uint64_t inbound_find_peer = 0;
    uint64_t inbound_store = 0;
    uint64_t inbound_rate_limited = 0;
    uint64_t store_rejected = 0;
    uint64_t help_walks_known = 0;
    uint64_t help_walks_strangers = 0;
    uint64_t help_answered_held = 0;
    uint64_t help_deadline_answers = 0;
    /** Asks that waited for a walk for their asker still settling after its deadline. */
    uint64_t help_waited = 0;
    /** Asks answered `unfinished` at once: one already waited for that walk. */
    uint64_t help_busy = 0;
    uint64_t help_refused_helper = 0;
    uint64_t help_refused_strangers = 0;
    uint64_t help_refused_network = 0;
    uint64_t help_refused_asker = 0;
    size_t help_in_flight = 0;
  };

  /** `clocks`: wall for a stored record's expiry, steady for the per-peer rate window (DhtClocks). */
  DhtServer(pp::amp::AmpRuntime& runtime, DhtRecordStore& store, const DhtRoutingTable& table,
            NoteHeardOnLink note_heard, WorkerPost post_worker = {}, DhtClocks clocks = {});
  /** With the address-only NoteHeard, until the next major. */
  DhtServer(pp::amp::AmpRuntime& runtime, DhtRecordStore& store, const DhtRoutingTable& table, NoteHeard note_heard,
            WorkerPost post_worker = {}, DhtClocks clocks = {});
  ~DhtServer();

  DhtServer(const DhtServer&) = delete;
  DhtServer& operator=(const DhtServer&) = delete;

  /** Uses local_peer_id, participate, the inbound rate limits, and help, help_limits and help_priority. */
  void Configure(const AmpDhtProtocolConfig& config);
  void SetHelpWalks(HelpWalks walks);
  /** `help` set and taking part. */
  bool Helps() const;
  void Start();
  void Stop();
  bool IsStarted() const { return started_; }

  Stats InboundStats() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  pp::amp::AmpRuntime& runtime_;
  bool started_ = false;
};

} // namespace pp::mesh
