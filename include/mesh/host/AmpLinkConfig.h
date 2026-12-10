#pragma once

#include "amp/link/Types.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace pp::mesh {

/**
 * Keepalive cadences (call-path-resilience K008). Amp ≥ keepalive v2 announces the cadence to the
 * peer, which widens its liveness window to 5/2 × cadence and echoes each keepalive
 * (pp-cpp-amp docs/KEEPALIVE.md), so these only need to beat NAT mapping timeouts:
 * - hot: relay reservations / standby paths — cellular CGNAT can drop idle UDP in 20–30 s;
 * - warm: chat peers — also bounds dead-peer detection to ~1 min.
 */
inline constexpr std::chrono::milliseconds kProductHotKeepaliveInterval{10'000};
inline constexpr std::chrono::milliseconds kProductWarmKeepaliveInterval{25'000};

/**
 * A server's link table (a ServingNode's: MakeMeshLinkConfig). Amp's defaults (48 links, 16 handshakes pending) fit a
 * device. A node that serves others — seeds, relays, DHT, directory — gets one link per client: with the device size a
 * seed's table filled from a handful of devices and labs (dead links stay until their liveness window ends) and it
 * refused everyone ("its link table is full"), so no phone could park on it and every answer waited out the seed park.
 */
/**
 * A server's table by default (the operator's mesh.capacity.links overrides it). Measured on a two-core node,
 * Release, clients parked and renewing every 10 s, with pp-cpp-amp v5.1.0 (pp-browser docs/ops/STRESS_LAB.md,
 * 2026-11-08): 6k links 5 % of a core, 12k 17 %, 20k 46 %, ~20 KB each; past ~23k the one pump thread saturates.
 * 16384 keeps an idle table near a third of a core, with busy / full from ~11.5k / ~15.6k. (8192 under Amp v5.0.3,
 * whose walks every pump round cost a node ~40 % of a core at 6k.)
 */
inline constexpr size_t kServerMaxLinks = 16384;
inline constexpr size_t kServerMaxPendingInbound = 128;
/**
 * The UDP socket buffers a host others connect to asks for (receive and send): bursts wait in the kernel instead of
 * being dropped while the pump works. Linux grants at most net.core.rmem_max / wmem_max (pp-node's packaging raises
 * them; pp-browser docs/ops/BUILD.md); a device keeps the OS default.
 */
inline constexpr size_t kServerUdpBufferBytes = 8 * 1024 * 1024;

/**
 * What a host is for (pp-dude CR031 step 4d): its preset limits (PresetFor) — the link table and what Amp's budgets let
 * a stranger or a peer make it do (pp-cpp-amp docs/HOST_API.md 3d). Said, never inferred (v12): a host that serves
 * others (MeshHostConfig::services) is a ServingNode, and Start refuses a Phone or Desktop that serves.
 */
enum class MeshRole { Desktop, Phone, ServingNode };
const char* MeshRoleName(MeshRole role);

/**
 * A host's limits, in one place (v12; CR031 step 9): the link table, Amp's budgets, the io lane's turn budget and the
 * live paths' timers. One struct twice: a role's preset (PresetFor: every field set) and a host's overrides
 * (MeshHostConfig::limits: each field set replaces the preset's, one unset keeps it). EffectiveLimits merges the two —
 * what the host runs with, every field set (MeshHost::Limits, the operator snapshot's `limits`). For an Amp budget, 0
 * turns that limit off (Amp's meaning). An honest peer stays far under every budget; past one, a datagram is dropped
 * (its dialer resends) or an open refused — a delay, not a failure, for the honest.
 */
struct MeshLimits {
  // The link table.

  /** Links in Amp's table: one per peer, a serving node's one per client (kServerMaxLinks; was capacity.links). */
  std::optional<size_t> max_links;
  /** Inbound handshakes pending at once: under half the table, so a flood cannot fill it. */
  std::optional<size_t> max_pending_inbound;

  // Amp's budgets (each per window of 1 s but the rekey interval).

  /**
   * Datagrams naming no association from one source (an IPv4 address, an IPv6 /64) a second. A serving node's is
   * generous: one carrier CGNAT address fronts hundreds of phones, which redial together after a carrier blip, each
   * hello resent up to 6 times — 256 lets ~40 fresh handshakes a second through from one address.
   */
  std::optional<uint32_t> per_source;
  /** Sources counted in one window. */
  std::optional<size_t> max_sources;
  /**
   * Plain datagrams one association takes before it has keys. Amp seals only once the whole handshake is done, and
   * its chunks are resent and acked plain until then, so the need grows with the RTT: measured (park_test's slow
   * seeds) 64 passes at 100 ms, not at 200; 96 at 1.5 s; 128 at 2 s. 256 for every role leaves room.
   */
  std::optional<uint32_t> per_association;
  /**
   * Channel opens one peer may send a second. A serving node's allows a relay in front of many clients opening a
   * circuit's carrier channel each to it, and a hosted ledger's RPC, one channel a request: honest clients measured
   * ~125 a second each, a ledger relay forwards thousands a second to its beacon (pp-dude CR031 step 6).
   */
  std::optional<uint32_t> opens;
  /** A peer's rekey requests answered at most this often (Amp rekeys only when asked; one held completes late). */
  std::optional<std::chrono::milliseconds> min_rekey_interval;

  // The io lane.

  /**
   * How long one turn of the io lane runs its posted tasks and timers before it yields to the socket, the link walk
   * and keepalives (Amp's SetTurnBudget; the rest run in the next turn, at once). A device's lane carries the app's
   * bursts — a reconnect storm, a large sync — that must not starve its calls: 10 ms for every role (a burst on a
   * node's lane must not starve its keepalives either). 0: no budget.
   */
  std::optional<std::chrono::microseconds> turn_budget;

  // The live paths' timers (mesh/live: LivePaths).

  /** A heartbeat on the active path at least this often (500 ms), and on a standby (10 s). */
  std::optional<std::chrono::milliseconds> active_heartbeat;
  std::optional<std::chrono::milliseconds> standby_heartbeat;
  /** The active path silent this long fails over to the standby (1.5 s), and is lost (3 s). */
  std::optional<std::chrono::milliseconds> active_silence_failover;
  std::optional<std::chrono::milliseconds> active_silence_lost;
  /** k4: how long a set that lost its last path waits for a new one before it is gone (30 s). */
  std::optional<std::chrono::milliseconds> reconnect_window;
  /** k3: how long a migration's handshake may take once its control channel is open (5 s). */
  std::optional<std::chrono::milliseconds> migrate_timeout;
};

/** The role's preset: every field set — the defaults a host takes unless its configuration overrides them. */
MeshLimits PresetFor(MeshRole role);
/**
 * `preset` with `overrides`' set fields replacing its own: what a host runs with. A table sized by `overrides` alone
 * keeps its pending handshakes under half of it (at most the preset's).
 */
MeshLimits EffectiveLimits(const MeshLimits& preset, const MeshLimits& overrides);
/** EffectiveLimits(PresetFor(role), overrides). */
MeshLimits EffectiveLimits(MeshRole role, const MeshLimits& overrides = {});

/**
 * PeerLinkConfig for the product mesh (MeshHost) — tests use the same config: the link table, the keepalives and Amp's
 * budgets of `limits` (effective: every field set; one unset keeps Amp's default). Amp's ValidatePeerLinkConfig checks
 * the result; MeshHost::Start fails on a bad one.
 */
pp::amp::PeerLinkConfig MakeMeshLinkConfig(const MeshLimits& limits);
/** MakeMeshLinkConfig(EffectiveLimits(role)). */
pp::amp::PeerLinkConfig MakeMeshLinkConfig(MeshRole role);

} // namespace pp::mesh
