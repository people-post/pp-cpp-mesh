#pragma once

#include "amp/link/AmpStack.h"
#include "amp/link/Types.h"
#include "common/Error.h"
#include "mesh/host/MeshHost.h"

#include <memory>
#include <string>
#include <vector>

namespace pp::mesh::test {

// What a probe or a bench does to a mesh host that no product does (pp-dude capability-repos CR031 step 9; v12): put a
// stack it built under the host, and work its links by hand. Tests and probes only (pp_mesh_testing): a product
// reaches a peer through MeshPort and the host methods. Each answers safely while Amp is down.

/** Who drives an attached stack's Amp turn loop. */
enum class AttachDrive {
  /** The caller Ticks the host (VirtualClock / MemoryDatagramIo tests: the driver thread is not clock-safe). */
  Manual,
  /** The host's own driver thread and executors, as a product's Start (wall-clock harnesses, pp-dude's call probe). */
  MeshPump,
};

/**
 * Run `host` on a stack the caller built (MemoryDatagramIo and a VirtualClock in a test, a real socket in a probe),
 * listening at `listen_multiaddr`; `drive` says who drives it. What MeshHost::AttachAmpStack was (v12: here only).
 */
Roe<void> AttachAmpStack(MeshHost& host, std::unique_ptr<pp::amp::AmpStack> stack, std::string listen_multiaddr = {},
                         AttachDrive drive = AttachDrive::Manual);

/**
 * Dial `peer_key` now — its registered addresses (Amp's EnsureAssociation): a probe's association by hand. `done` once,
 * on the io lane; at once with Generic while Amp is down.
 */
void EnsureAssociation(MeshHost& host, const std::string& peer_key, pp::amp::LinkCb done);
/** Stop a dial to `peer_key` under way (Amp's AbortInflightDial): a probe's dirty dial book. */
void AbortInflightDial(MeshHost& host, const std::string& peer_key);
/** Keep `peer_key`'s link at the hot keepalive tier (Amp's MarkHot): a probe's relay link held up between calls. */
void MarkHot(MeshHost& host, const std::string& peer_key);
/**
 * The addresses this node's punch offers as its own candidates (the punch coordinator's): a probe behind a known NAT
 * mapping. False while the punch is not running.
 */
bool SetPunchLocalCandidateAddrs(MeshHost& host, std::vector<std::string> addrs);

} // namespace pp::mesh::test
