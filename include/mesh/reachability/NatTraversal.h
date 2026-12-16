#pragma once

#include "common/Error.h"

#include <cstdint>
#include <string>

namespace pp::mesh {

struct UpnpMappingResult {
  bool ok = false;
  std::string external_ip;
  int external_port = 0;
  std::string error;
  /** An IGD answered (a refusal or a private WAN address, not silence). `external_ip` is set when it told. */
  bool igd_found = false;
};

/** Try UPnP IGD UDP port mapping WAN→internal (Amp listen), for `lease_s` (renew by asking again). */
UpnpMappingResult TryUpnpUdpPortMapping(int internal_port, int external_port = 0, uint32_t lease_s = 86400);

struct UpnpPinholeResult {
  bool ok = false;
  /** The IGD's id for the pinhole: renew and delete by it. */
  std::string unique_id;
  bool igd_found = false;
  std::string error;
};

/**
 * Open (or, with `renew_id`, renew) an IGDv2 WANIPv6FirewallControl pinhole: inbound UDP from anywhere to
 * `ipv6`:`port`, for `lease_s`.
 */
UpnpPinholeResult TryUpnpUdpPinhole(const std::string& ipv6, int port, uint32_t lease_s,
                                    const std::string& renew_id = {});

/** Remove a pinhole (best-effort). */
void ReleaseUpnpUdpPinhole(const std::string& unique_id);

/** Remove a prior UPnP UDP mapping (best-effort). */
void ReleaseUpnpUdpPortMapping(int external_port);

} // namespace pp::mesh
