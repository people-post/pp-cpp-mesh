#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace pp::mesh::reachability_netif {

/** Global (non-link-local, non-ULA, non-loopback) IPv6 addresses. Empty on Win32. */
std::vector<std::string> GlobalIpv6Addresses();

/** Public (non-RFC1918) IPv4 addresses on local interfaces. Empty on Win32. */
std::vector<std::string> PublicIpv4Addresses();

struct LanIpv4If {
  std::string ip;
  std::string ifname;
  bool up_running_non_loopback = false;
};

/** IPv4 unicast addresses with interface metadata for call-scoped LAN advertise. */
std::vector<LanIpv4If> LanIpv4Interfaces();

/**
 * The networks this machine's interfaces are attached to, as prefixes ("203.0.113.0/24", "2001:db8::/64"), each once,
 * in the order listed: every interface that is up, from its address and netmask (POSIX) or on-link prefix length
 * (Windows). Loopback interfaces, IPv6 link-local addresses and a prefix of 0 are left out (Amp's fixed local ranges
 * hold the first two; the last would hold everything). Empty when none could be read.
 */
std::vector<std::string> AttachedNetworks();

/** The prefix length of a netmask (`bytes` long, network order); -1 when its ones do not all lead. */
int PrefixLengthOfMask(const unsigned char* mask, std::size_t bytes);
/** Clears every bit of `addr` (`bytes` long) after the first `prefix_len`: the network's own address. */
void KeepNetworkBits(unsigned char* addr, std::size_t bytes, int prefix_len);

} // namespace pp::mesh::reachability_netif
