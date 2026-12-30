#pragma once

#include "amp/L1/Types.h"
#include "amp/link/LinkIdentity.h"

#include <string>
#include <string_view>
#include <vector>

namespace pp::mesh {

/**
 * The network an address is in, for the help limits and the pace of helped walks' dials (docs/DHT.md § 8.3): its IPv4
 * /24 or IPv6 /48 ("ip4:203.0.113", "ip6:2001:db8:1"); an IPv4 address carried in IPv6 (::ffff:a.b.c.d) is that IPv4
 * address's /24.
 */
std::string NetworkOfEndpoint(const pp::adp::IpEndpoint& endpoint);

/**
 * An asker's network for the help limits (§ 8.3): `NetworkOfEndpoint` of its link's remote address when the link is
 * direct or punched, and of the far side of the direct link under it when the link runs over a carrier
 * (`carrier_remote`): an address of a link this host holds, never a PeerId the asker could choose. Empty when neither
 * is known (the carrying link is gone).
 */
std::string NetworkOfLink(const pp::amp::LinkSnapshotEx& link);

/**
 * Where a peer whose word came over `link` is dialled (docs/DHT.md § 4.2): an ADP address naming `peer_id` on the
 * link's remote IP (family and IP), the IP the peer was just seen at. The dial book's address for the link's key
 * (`base.multiaddr`, where a dial of it goes) when it is the link's remote endpoint itself, IP and port; else the first
 * of `record_multiaddrs` (its own signed record's, null when none is held) on that IP, at its port; else the dial
 * book's address when it is on that IP. Empty when none is, when its record names no address (it publishes relays
 * only), when the link is not `peer_id`'s, and for a carried link, which has no remote IP of the peer's.
 */
std::string AddressOnLink(const std::string& peer_id, const pp::amp::LinkSnapshotEx& link,
                          const std::vector<std::string>* record_multiaddrs);

/** The network a dial to `multiaddr` reaches: `NetworkOfEndpoint`, or `kHostnameNetwork` for a hostname (all share
 * one, as it is not resolved yet), or empty when it does not parse. */
std::string NetworkOfAddress(std::string_view multiaddr);
inline constexpr const char* kHostnameNetwork = "dns";

} // namespace pp::mesh
