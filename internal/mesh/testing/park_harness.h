#pragma once

#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "common/Error.h"
#include "mesh/host/MeshHost.h"
#include "mesh/reach/AmpCircuitHopReach.h"
#include "mesh/reach/CircuitRendezvousCoordinator.h"
#include "mesh/types/MeshHopTypes.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pp::mesh::test {

/**
 * The park on a bench (docs/PEER_REACH.md § the park): a phone's MeshHost and its CircuitRendezvousCoordinator,
 * and relays, on one MemoryDatagramHub and one VirtualClock, driven by hand (no threads). The coordinator is the
 * product's; only its deps (the surface, the seeds) are the bench's.
 *
 * A relay answers (a MeshHost whose circuit relay server takes reservations), answers slowly (the same, behind a
 * DelayedDatagramIo: every exchange with it takes `rtt_ms` longer — a relay an ocean away) or is unreachable (an
 * address nothing reads: every datagram to it is lost, as to a relay behind a firewall that drops them). Time moves
 * only in RunUntil, so a test can say how long the park took, in virtual milliseconds.
 *
 * The dial side too: AddCaller puts a caller on the hub whose circuit reach (the product's AmpCircuitHopReach)
 * bridges to the phone through the relays, in the order added — so a test can say how long a circuit took.
 */
class ParkHarness {
public:
  enum class RelayKind {
    Answers,
    Slow,
    Unreachable,
  };

  static pp::Roe<std::unique_ptr<ParkHarness>> Create();
  ~ParkHarness();
  ParkHarness(const ParkHarness&) = delete;
  ParkHarness& operator=(const ParkHarness&) = delete;

  /**
   * A relay on the phone's rendezvous surface (in the order added), and one of its bootstrap seeds when `seed`;
   * a Slow one takes `rtt_ms` longer for every exchange. Returns its PeerId.
   */
  pp::Roe<std::string> AddRelay(RelayKind kind, bool seed = true, int64_t rtt_ms = 500);

  /**
   * A caller on the hub, its circuit reach bridging through the relays added so far and later, in the order added
   * (its envelope on the bench's clock). Call once.
   */
  pp::Roe<void> AddCaller();
  /** The caller's circuit reach (AddCaller first). */
  AmpCircuitHopReach& CallerReach() { return *caller_reach_; }
  MeshHost& Caller() { return *caller_; }
  /** The phone's PeerId: what the caller reaches. */
  const std::string& PhonePeerId() const { return phone_peer_id_; }

  /** What the app kept from earlier runs (MeshHopPolicy::last_good_relays), best first. */
  void SetLastGoodRelays(std::vector<std::string> relays) { last_good_relays_ = std::move(relays); }
  /** The relays the park told it took a new reservation (CircuitRendezvousDeps::on_parked), in order. */
  const std::vector<std::string>& ParkedTold() const { return parked_told_; }

  /** What CircuitRendezvousDeps::wants_park answers (true unless set). */
  void SetWantsPark(bool wants) { wants_park_ = wants; }
  /** The phone dials `relay_peer_id` on its own, outside any park: a reconnect the re-park listener hears. */
  void ConnectPhoneTo(const std::string& relay_peer_id);
  bool PhoneConnectedTo(const std::string& relay_peer_id);
  /** The phone knows `relay_peer_id`'s address (as from a record it read), with no dial: registered only. */
  void PhoneKnowsAddressOf(const std::string& relay_peer_id);
  /** The phone's dial book forgets `relay_peer_id`'s addresses (a job put its book back, or the key cap dropped it). */
  void PhoneForgetsAddressOf(const std::string& relay_peer_id);
  /** Takes `relay_peer_id` off the phone's rendezvous surface and seeds, or puts it back (a relay list change). */
  void SetOnSurface(const std::string& relay_peer_id, bool on_surface);

  CircuitRendezvousCoordinator& Park() { return park_; }
  MeshHost& Phone() { return *phone_; }
  /** An answering relay's host (null for an unreachable one, or an unknown PeerId). */
  MeshHost* RelayHost(const std::string& peer_id);

  /** Virtual milliseconds since Create. */
  int64_t ElapsedMs() const;
  /** Moves virtual time on in `step_ms` steps, ticking every host, until `done()` or `max_ms` have passed. */
  bool RunUntil(const std::function<bool()>& done, int64_t max_ms, int64_t step_ms = 10);
  /** The relays the phone holds a circuit reservation on. */
  std::vector<std::string> Parked();
  bool ParkedOn(const std::string& relay_peer_id);

private:
  ParkHarness() = default;
  struct Relay {
    std::string peer_id;
    std::string multiaddr;
    bool seed = false;
    bool on_surface = true;
    std::unique_ptr<MeshHost> host; // null: unreachable
  };
  /** delay_ms > 0: the host's received datagrams arrive that much later (DelayedDatagramIo). */
  pp::Roe<std::unique_ptr<MeshHost>> MakeHost(const pp::adp::IpEndpoint& addr, std::string* peer_id,
                                              std::string* multiaddr, int64_t delay_ms = 0);
  std::vector<MeshHopCandidate> Candidates(bool seeds_only) const;
  void TickAll();

  std::shared_ptr<pp::adp::VirtualClock> clock_;
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub_;
  int64_t start_ms_ = 0;
  std::unique_ptr<MeshHost> phone_;
  std::string phone_peer_id_;
  std::vector<Relay> relays_;
  std::vector<std::string> last_good_relays_;
  std::vector<std::string> parked_told_;
  bool wants_park_ = true;
  std::unique_ptr<MeshHost> caller_;
  std::unique_ptr<AmpCircuitHopReach> caller_reach_;
  CircuitRendezvousCoordinator park_;
};

} // namespace pp::mesh::test
