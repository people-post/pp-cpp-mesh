#pragma once

#include "mesh/reachability/Reachability.h"

#include <string>
#include <vector>

namespace pp::mesh {

/**
 * True when `ma` is a parseable ADP multiaddr with an IP address a peer can be reached at. Refused: a hostname; the
 * unspecified address (0.0.0.0, ::); loopback (127.0.0.0/8, ::1); link-local (169.254.0.0/16, fe80::/10); the
 * virtual bridge network 192.168.122.0/24. Judged by the address as parsed, so every spelling of one address is
 * judged alike, and an IPv4 address carried in IPv6 (::ffff:a.b.c.d) is judged as that IPv4 address.
 */
bool IsUsableAdpListen(const std::string& ma);

/** Observed Amp ADP listen candidates used for ch0 advertise and punch. */
struct AmpObservedAddrSet {
  std::vector<std::string> listen;    // bind + LAN expansion
  std::vector<std::string> upnp;      // the router mapping a dial-back reached (projects/home-reach HR002)
  std::vector<std::string> dial_back; // the address a dial-back reached
  std::vector<std::string> reflexive; // the seed-observed public endpoint: a NAT's, unverified (punch, ch0)

  /** Ordered unique ADP multiaddrs for ch0 / SetLocalListenMultiaddrs: all of them. */
  std::vector<std::string> MergedForAdvertise() const;
  /** Same merge, intended for punch candidate exchange. */
  std::vector<std::string> MergedForPunch() const;
  /**
   * What a row or record hands to dialers who were not in touch (HR002, HR007): without the unverified reflexive
   * endpoint, which only answers peers the host is already talking to.
   */
  std::vector<std::string> MergedVerified() const;
};

/**
 * Collect listen / UPnP / dial-back observed ADP multiaddrs.
 * Includes seed-observed reflexive public IPv4/IPv6 when dial-back probe reports it — required for cross-net when
 * LAN-only listen + no UPnP.
 */
AmpObservedAddrSet CollectAmpObservedAddrs(const std::string& amp_listen_multiaddr, const std::string& local_peer_id,
                                           const ReachabilitySnapshot& snapshot);

} // namespace pp::mesh
