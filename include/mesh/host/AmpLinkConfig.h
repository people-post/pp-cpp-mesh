#pragma once

#include "amp/link/Types.h"
#include "mesh/types/MeshLimits.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace pp::mesh {

/**
 * Keepalive cadences. Amp ≥ keepalive v2 announces the cadence to the peer, which widens its liveness window to
 * 5/2 × cadence and echoes each keepalive (pp-cpp-amp docs/KEEPALIVE.md), so these only need to beat NAT mapping
 * timeouts:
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
 * A server's table by default (the operator's mesh.limits.max_links overrides it). Measured on a two-core node,
 * Release, clients parked and renewing every 10 s, with pp-cpp-amp v5.1.0 (a stress lab, 2026-11-08): 6k links 5 % of
 * a core, 12k 17 %, 20k 46 %, ~20 KB each; past ~23k the one pump thread saturates. 16384 keeps an idle table near a
 * third of a core, with busy / full from ~11.5k / ~15.6k. (8192 under Amp v5.0.3, whose walks every pump round cost a
 * node ~40 % of a core at 6k.)
 */
inline constexpr size_t kServerMaxLinks = 16384;
inline constexpr size_t kServerMaxPendingInbound = 128;
/**
 * The UDP socket buffers a host others connect to asks for (receive and send): bursts wait in the kernel instead of
 * being dropped while the pump works. Linux grants at most net.core.rmem_max / wmem_max (a serving node's packaging
 * raises them); a device keeps the OS default.
 */
inline constexpr size_t kServerUdpBufferBytes = 8 * 1024 * 1024;

/**
 * What a host is for: its preset limits (PresetFor) — the link table and what Amp's budgets let
 * a stranger or a peer make it do (pp-cpp-amp docs/HOST_API.md 3d). Said, never inferred (v12): a host that serves
 * others (MeshHostConfig::services) is a ServingNode, and Start refuses a Phone or Desktop that serves.
 */
enum class MeshRole { Desktop, Phone, ServingNode };
const char* MeshRoleName(MeshRole role);

// A host's limits are mesh-types' MeshLimits (mesh/types/MeshLimits.h, v2.0): the role presets and the merge are here.

/**
 * The role's preset: every field set — the defaults a host takes unless its configuration overrides them. The six
 * live-path timers are set until v16.0.0, when they leave MeshLimits (pp-specs DG008).
 */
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
