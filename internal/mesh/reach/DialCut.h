#pragma once

// Internal to the mesh: the cut of a direct dial that a newer signed record leaves behind (docs/PEER_REACH.md § 4.4).

#include "amp/L1/Types.h"

#include <string>
#include <vector>

namespace pp::mesh {

class IChatPeerLinks;

/** `endpoint` with an IPv4 address carried in IPv6 (::ffff:a.b.c.d) read as that IPv4 address. */
pp::adp::IpEndpoint Unmapped(const pp::adp::IpEndpoint& endpoint);

/**
 * `multiaddrs` (a peer's newer signed record) cannot name `dialled`: none of them is on its IP and port (an IPv4
 * address carried in IPv6, ::ffff:a.b.c.d, read as that IPv4 address), none is a host name (not resolved here, it may
 * name the same), and at least one parses. Only then is a direct dial to `dialled` cut for them.
 */
bool CutsDialTo(const pp::adp::IpEndpoint& dialled, const std::vector<std::string>& multiaddrs);

/**
 * On the io lane, after `multiaddrs` were registered for `peer_key`: a direct dial under `peer_key` not connected yet
 * (IChatPeerLinks::InflightDirectDial) to an address they cannot name (CutsDialTo) is aborted, and a fresh dial
 * starts at once at what the dial book holds now. The abort is this host's own act: Amp arms no backoff and says no
 * DialFailed, so the peer reach record takes nothing from it; each caller joined to the cut dial hears "amp link: dial
 * aborted", and a later EnsureAssociation joins the fresh one. True when a dial was cut.
 */
bool CutDialNotNamed(IChatPeerLinks& links, const std::string& peer_key, const std::vector<std::string>& multiaddrs);

} // namespace pp::mesh
