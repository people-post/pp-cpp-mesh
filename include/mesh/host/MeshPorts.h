#pragma once

#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/LinkIdentity.h"
#include "mesh/host/MeshDialTypes.h"
#include "common/CodedFailure.h"
#include "common/Error.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pp::mesh {

/** Mesh-layer aliases for link UX (avoids feature → amp/link/Types.h). */
enum class MeshPeerLinkPhase {
  Unavailable,
  Idle,
  Dialing,
  Handshaking,
  Connected,
  Backoff,
};

struct MeshPeerLinkSnapshot {
  MeshPeerLinkPhase phase = MeshPeerLinkPhase::Unavailable;
  std::chrono::milliseconds backoff_remaining{0};
  std::string detail;
  bool has_endpoint = false;
  bool carrier_backed = false;
  std::string multiaddr;
  /**
   * The key's own dial-book record holds an address that is not there by a booking alone (Amp's
   * PeerLinkSnapshot::has_own_endpoint, v16.37; IDialRegistry::BookBehind). False by default, the safe side: a reader
   * that finds none finds or registers an address again, and never skips doing so.
   */
  bool has_own_endpoint = false;
};

MeshPeerLinkSnapshot ToMeshPeerLinkSnapshot(const pp::amp::PeerLinkSnapshot& snap);

using MeshWorkerPost = std::function<void(std::function<void()>)>;

struct MeshIoContext {
  MeshWorkerPost post_worker;
  /** AmpRuntime::PostToIo — L4 SM / channel-open polls. */
  MeshWorkerPost post_io;
  /** AmpRuntime::PostAfter — Amp-clock deadlines (AmpScheduleUntilSettled preferred path). */
  std::function<void(std::chrono::milliseconds, std::function<void()>)> post_after;
  std::string local_peer_id;
  std::string listen_multiaddr;
};

/** Returns true when `multiaddr` is a parseable ADP multiaddr. */
bool IsAdpMultiaddr(const std::string& multiaddr);

/** Extract PeerId from ADP multiaddr when present. */
std::optional<std::string> PeerIdFromAdpMultiaddr(const std::string& multiaddr);

/** UDP port from ADP multiaddr when parseable. */
std::optional<uint16_t> UdpPortFromAdpMultiaddr(const std::string& multiaddr);

} // namespace pp::mesh
