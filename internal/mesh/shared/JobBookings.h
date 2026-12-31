#pragma once

#include "amp/link/AmpRuntime.h"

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
 * When the last job on a key ends, its key is put back unless a job asked to keep it (`End`'s `keep`), and only while
 * the key's first address is one the jobs registered: an address registered for it meanwhile by anything else stays.
 * Put back is the address that was first when the first job began (registered again, unproven), or no key at all when
 * there was none; or the list the first job named (`Book`'s `put_back`). It reads the book from Amp alone
 * (PreferredMultiaddr).
 *
 * Any thread. Amp is called under its lock: Amp runs none of its callbacks under its own locks (they register
 * addresses themselves), so nothing Amp waits for waits for this one.
 */
class JobBookings : public std::enable_shared_from_this<JobBookings> {
public:
  /**
   * The one for `runtime`: the one a running job holds, else a new one. A job holds it from its Book to its End (in
   * the callbacks it waits on, which go with the runtime), so none outlives its runtime. Any thread.
   */
  static std::shared_ptr<JobBookings> Of(pp::amp::AmpRuntime& runtime);

  /** A lone one, for a test (held by a shared_ptr: an End off the lane holds it); the paths take `Of`'s. */
  explicit JobBookings(pp::amp::AmpRuntime& runtime);
  JobBookings(const JobBookings&) = delete;
  JobBookings& operator=(const JobBookings&) = delete;

  /**
   * A job on `peer_key` begins: `multiaddrs` are registered for it, unproven, each in front in turn (RegisterEndpoint;
   * one Amp refuses is not counted as the job's). With `put_back`, they replace the key's candidates instead (the job
   * dials them alone, RegisterEndpoints). The first job on the key remembers what to put back: `put_back` when given
   * (registered in its place, replacing the key's candidates), else the address first now. Each Book is followed by
   * one End.
   */
  void Book(const std::string& peer_key, const std::vector<std::string>& multiaddrs,
            std::optional<std::vector<std::string>> put_back = std::nullopt);
  /**
   * A job on `peer_key` ended; `keep`: what the jobs on it registered stays. The read of the book and the put-back are
   * one turn of the io lane, where a registration posted through a port also runs: one posted during the job lands
   * before the end (the key is left to it) or after it (it books the key again), never between. Off the lane it is
   * posted there.
   */
  void End(const std::string& peer_key, bool keep = false);
  /** The jobs running on `peer_key`. */
  size_t JobsOn(const std::string& peer_key) const;

private:
  struct Key {
    size_t jobs = 0;
    /** What the first job found: empty, no key. */
    std::vector<std::string> before;
    /** `before` replaces the key's candidates (Book's `put_back`), rather than going in front. */
    bool replace = false;
    std::vector<std::string> booked;
    bool kept = false;
  };
  void PutBackLocked(const std::string& peer_key, const Key& key);

  pp::amp::AmpRuntime& runtime_;
  mutable std::mutex mutex_;
  std::map<std::string, Key> keys_;
};

} // namespace pp::mesh
