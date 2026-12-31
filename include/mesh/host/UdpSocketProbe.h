#pragma once

#include "amp/L1/Types.h"

#include <chrono>
#include <cstdint>
#include <string>

namespace pp::mesh {

/**
 * Is Amp's UDP socket still alive? iOS can leave an app's socket dead across a suspend or a
 * path change: `sendto` fails or nothing is ever received, while HTTPS keeps working — and Amp
 * never says so (receive errors end the pump quietly). The probe sends a short datagram from the
 * socket to its own port and waits for any datagram to arrive; a short one is rejected by Amp
 * before any association sees it. A dead socket is reopened on its port when it can, so peers and relays still
 * reach us where they did; when it comes back on another port, the host's addresses follow it
 * (UdpSocketCheck::port_changed).
 */
struct UdpSocketProbeResult {
  bool ok = false;
  /** Why not: the send's error (with errno) or that nothing arrived. */
  std::string error;
};

/** Why the socket was checked. */
enum class UdpSocketCheckReason : uint8_t {
  /** An online network change (MeshHost::OnLocalNetworkChanged). */
  NetworkChange,
  /** The product asked (the app came back to the foreground). */
  Requested,
  /** A receive failed (not "nothing ready": Endpoint's receive error observer) — iOS's defunct socket says ENOTCONN. */
  ReceiveError,
};

/** Receive errors check the socket at most this often (they come every round while it is dead). */
inline constexpr std::chrono::milliseconds kReceiveErrorCheckGap{5000};

/** What `MeshHost::EnsureUdpSocketAlive` found and did. */
struct UdpSocketCheck {
  UdpSocketCheckReason reason = UdpSocketCheckReason::Requested;
  /** The socket answered the first probe: nothing done. */
  bool was_alive = false;
  /**
   * It did not: it was closed and bound again (`DatagramIo::Reopen`) — on its port when it can; a port the system
   * picked that is now in use is given up for another (port_changed), and a port the host named that is now in use
   * fails the reopen (not reopened; `error` says why).
   */
  bool reopened = false;
  /**
   * The reopen came back on another port. Before this check is told, the host's listen address
   * (MeshHost::AmpListenMultiaddr), Amp's listen addresses, the punch candidates and the connectivity's local view name
   * the new port: a holder of the address reads it again. A router mapping held for the old port is deleted at the
   * reprobe that follows, which maps the new one. What helpers observed for the old port (their dial-back, a mapped
   * address, the reach verdict) stays among the advertised addresses, beside the new port, until that reprobe ends
   * (kReachabilityReprobeAfterNetworkChange after the check, then the probe) — as after a network change. A listen
   * address that cannot take the new port (the socket says port 0, or the address names a hostname) stays as it was,
   * and the host logs a warning.
   */
  bool port_changed = false;
  /** Alive now: the first probe, or the one after the reopen, answered. */
  bool alive = false;
  /** Why it was dead, and why the reopen or the probe after it failed. */
  std::string error;
};

/** One wait per send: a busy lane gets a second, longer chance before the socket is called dead. */
inline constexpr std::chrono::milliseconds kUdpSocketProbeFirstWait{300};
inline constexpr std::chrono::milliseconds kUdpSocketProbeSecondWait{1000};

/** Where the probe goes: the socket's own address, or loopback of its family when it is bound to any. */
adp::IpEndpoint UdpSocketProbeTarget(const adp::IpEndpoint& local);

} // namespace pp::mesh
