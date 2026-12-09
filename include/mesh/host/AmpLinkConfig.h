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
 * Link-table size by what the host is for. Amp's defaults (48 links, 16 handshakes pending) fit a
 * device. A node that serves others — seeds, relays, DHT, directory — gets one link per client:
 * with the device size a seed's table filled from a handful of devices and labs (dead links stay
 * until their liveness window ends) and it refused everyone ("its link table is full"), so no
 * phone could park on it and every answer waited out the seed park.
 *
 * Superseded by MeshRole and MakeMeshLinkConfig (a role's table and its budgets); leaves at v12.
 */
enum class AmpLinkTable { Device, Server };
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
 * pp-cpp-amp's Endpoint accepts this many connections unless told otherwise (Endpoint::max_accepted_conns_). Read only
 * by AcceptedConnectionsFor: leaves with it at v12.
 */
inline constexpr size_t kAmpDefaultAcceptedConnections = 4096;
/**
 * The UDP socket buffers a host others connect to asks for (receive and send): bursts wait in the kernel instead of
 * being dropped while the pump works. Linux grants at most net.core.rmem_max / wmem_max (pp-node's packaging raises
 * them; pp-browser docs/ops/BUILD.md); a device keeps the OS default.
 */
inline constexpr size_t kServerUdpBufferBytes = 8 * 1024 * 1024;

/**
 * PeerLinkConfig for the product mesh with Amp's budgets off — the link table and the keepalives only. `server_links`
 * sizes a Server table (0: kServerMaxLinks); pending handshakes stay under half of it, so a flood still cannot fill
 * the table. Superseded by MakeMeshLinkConfig (a role's table and its budgets), which MeshHost uses; leaves at v12
 * (MakeMeshLinkConfig keeps building on it inside).
 */
pp::amp::PeerLinkConfig MakeProductAmpLinkConfig(AmpLinkTable table = AmpLinkTable::Device, size_t server_links = 0);

/**
 * What a host is for (pp-dude CR031 step 4d): it picks the link table and what Amp's budgets let a stranger or a peer
 * make it do (pp-cpp-amp docs/HOST_API.md 3d, off by default in Amp v7.x). A host that serves others (relay, DHT,
 * directory) is a ServingNode whatever its product says.
 */
enum class MeshRole { Desktop, Phone, ServingNode };
const char* MeshRoleName(MeshRole role);

/**
 * A role's budgets (each per window of 1 s but the rekey interval). An honest peer stays far under them; past one, a
 * datagram is dropped (its dialer resends) or an open refused — a delay, not a failure, for the honest.
 */
struct MeshRoleBudgets {
  /**
   * Datagrams naming no association from one source (an IPv4 address, an IPv6 /64) a second. A serving node's is
   * generous: one carrier CGNAT address fronts hundreds of phones, which redial together after a carrier blip, each
   * hello resent up to 6 times — 256 lets ~40 fresh handshakes a second through from one address.
   */
  uint32_t per_source = 0;
  /** Sources counted in one window. */
  size_t max_sources = 0;
  /**
   * Plain datagrams one association takes before it has keys. Amp seals only once the whole handshake is done, and
   * its chunks are resent and acked plain until then, so the need grows with the RTT: measured (park_test's slow
   * seeds) 64 passes at 100 ms, not at 200; 96 at 1.5 s; 128 at 2 s. 256 for every role leaves room.
   */
  uint32_t per_association = 0;
  /**
   * Channel opens one peer may send a second. A serving node's allows a relay in front of many clients opening a
   * circuit's carrier channel each to it, and a hosted ledger's RPC, one channel a request: honest clients measured
   * ~125 a second each, a ledger relay forwards thousands a second to its beacon (pp-dude CR031 step 6).
   */
  uint32_t opens = 0;
  /** A peer's rekey requests answered at most this often (Amp rekeys only when asked; one held completes late). */
  std::chrono::milliseconds min_rekey_interval{0};
  /**
   * How long one turn of the io lane runs its posted tasks and timers before it yields to the socket, the link walk
   * and keepalives (Amp's SetTurnBudget; the rest run in the next turn, at once). A device's lane carries the app's
   * bursts — a reconnect storm, a large sync — that must not starve its calls: 10 ms, as pp-dude set it itself until
   * v11.3, for every role (pp-dude's desktop node role is a serving node; a burst on a node's lane must not starve
   * its keepalives either). 0: no budget.
   */
  std::chrono::microseconds turn_budget{0};
};
/** The role's preset: the defaults a host takes unless its configuration overrides them (MeshTuning). */
MeshRoleBudgets BudgetsFor(MeshRole role);

/**
 * What a host's configuration overrides of its role's preset (MeshHostConfig::tuning; pp-dude CR031 step 8): each
 * field set replaces the role's value, one unset keeps it. 0 turns that limit off (Amp's meaning). pp-node's operator
 * config and the product's config fill it; the link table's size is `MeshHostConfig::capacity.links`.
 */
struct MeshTuning {
  std::optional<uint32_t> per_source;
  std::optional<size_t> max_sources;
  std::optional<uint32_t> per_association;
  std::optional<uint32_t> opens;
  std::optional<std::chrono::milliseconds> min_rekey_interval;
  std::optional<std::chrono::microseconds> turn_budget;
};
/** The role's preset with `tuning`'s overrides applied: what the host runs with (the operator snapshot says it). */
MeshRoleBudgets EffectiveBudgets(MeshRole role, const MeshTuning& tuning);

/**
 * PeerLinkConfig for the product mesh (MeshHost) — tests use the same config: the role's link table (a ServingNode's
 * sized by `server_links`, as MakeProductAmpLinkConfig's Server table) and its budgets on, `tuning`'s overrides
 * applied (EffectiveBudgets). Amp's ValidatePeerLinkConfig checks the result; MeshHost::Start fails on a bad one.
 */
pp::amp::PeerLinkConfig MakeMeshLinkConfig(MeshRole role, size_t server_links = 0, const MeshTuning& tuning = {});

/**
 * How many connections the Amp endpoint accepts for a link table: every link a peer opens is one, plus the handshakes
 * waiting for a slot — never fewer than Amp's own default, so a device's endpoint is as before. (Left at Amp's
 * default, 4096, the endpoint capped a node there whatever its table said.)
 *
 * Unused since Amp v7.2; leaves at v12 (with kAmpDefaultAcceptedConnections). Amp's PeerLinkManager derives the
 * endpoint's cap from max_links and max_pending_inbound itself; nothing but this repo's tests calls it.
 */
size_t AcceptedConnectionsFor(const pp::amp::PeerLinkConfig& config);

} // namespace pp::mesh
