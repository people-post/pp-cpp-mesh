#pragma once

#include "amp/link/AmpRuntime.h"
#include "common/SerialExecutor.h"

#include <atomic>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {

/**
 * The addresses a job (a punch, a DHT ask) registers in Amp's dial book for its own peer, and the book put back as the
 * job found it when the job ends (docs/PEER_REACH.md § 4.2b). One for each runtime (`Of`): the jobs of every path on a
 * key count together, and the last one to end puts the book back for all of them.
 *
 * What is put back is what the book held that no job booked: the address first when the first job began (or no key at
 * all), or the list a job named (`Book`'s `put_back`); and an address registered by anything else while a job ran, once
 * a later job finds it first, in front of that. When the last job on a key ends, its key is put back unless a job kept
 * it (`Booking::End`'s `keep`), and only while the key's first address is one the jobs booked: an address registered
 * meanwhile and still first stays. It reads the book from Amp alone (PreferredMultiaddr).
 *
 * Every read of the book and the registration or put-back that follows it run in one turn of the io lane, where
 * registrations posted through the ports also run: a `Book` is on the lane (every job begins there), and an end off it
 * is posted there.
 *
 * Any thread. Amp is called under its lock: Amp runs none of its callbacks under its own locks (they register
 * addresses themselves), so nothing Amp waits for waits for this one.
 */
class JobBookings : public std::enable_shared_from_this<JobBookings> {
public:
  /**
   * One job's booking: ended by `End`, or, when its last holder lets it go first (a callback dropped uncalled), ended
   * then as not kept. A job holds it in the callbacks it waits on.
   */
  class Booking {
  public:
    ~Booking();
    Booking(const Booking&) = delete;
    Booking& operator=(const Booking&) = delete;
    /** The job ended; `keep`: what the jobs on its key registered stays. Once; later calls change nothing. */
    void End(bool keep = false);

  private:
    friend class JobBookings;
    Booking(std::shared_ptr<JobBookings> owner, std::string peer_key)
        : owner_(std::move(owner)), peer_key_(std::move(peer_key)) {}
    std::shared_ptr<JobBookings> owner_;
    std::string peer_key_;
    std::atomic<bool> ended_{false};
  };

  /**
   * The one for `runtime`: the one a running job holds, else a new one. A job holds it from its Book to its end (its
   * Booking), so none outlives its runtime's lane. An end posted while the runtime stops or after it went is dropped:
   * the book is not put back then (a stopped runtime is not started again; its host makes a new one). Any
   * thread.
   */
  static std::shared_ptr<JobBookings> Of(pp::amp::AmpRuntime& runtime);

  /** A lone one, for a test (held by a shared_ptr); the paths take `Of`'s. */
  explicit JobBookings(pp::amp::AmpRuntime& runtime);
  JobBookings(const JobBookings&) = delete;
  JobBookings& operator=(const JobBookings&) = delete;

  /**
   * A job on `peer_key` begins: `multiaddrs` are registered for it, unproven, each in front in turn (RegisterEndpoint;
   * one Amp refuses is not counted as the job's). With `put_back`, they replace the key's candidates instead (the job
   * dials them alone, RegisterEndpoints), and `put_back` is what the key gets back, in place of its candidates. On the
   * io lane, in one turn.
   */
  std::shared_ptr<Booking> Book(const std::string& peer_key, const std::vector<std::string>& multiaddrs,
                                std::optional<std::vector<std::string>> put_back = std::nullopt);
  /** The jobs running on `peer_key`. */
  size_t JobsOn(const std::string& peer_key) const;
  /** What the jobs running on `peer_key` registered for it. */
  std::vector<std::string> BookedOn(const std::string& peer_key) const;

private:
  struct Key {
    size_t jobs = 0;
    /** What the key gets back: empty, no key. */
    std::vector<std::string> before;
    /** `before` replaces the key's candidates (a job's `put_back`), rather than going in front. */
    bool replace = false;
    std::vector<std::string> booked;
    bool kept = false;
  };
  /** A job on `peer_key` ended: on the lane now, or posted there (`posted`: always posted). */
  void EndJob(const std::string& peer_key, bool keep, bool posted);
  void EndOnLane(const std::string& peer_key, bool keep);
  void PutBackLocked(const std::string& peer_key, const Key& key);

  pp::amp::AmpRuntime& runtime_;
  /** The runtime's io lane; it may outlive the runtime, and then drops what is posted to it. */
  std::shared_ptr<SerialExecutor> lane_;
  mutable std::mutex mutex_;
  std::map<std::string, Key> keys_;
};

} // namespace pp::mesh
