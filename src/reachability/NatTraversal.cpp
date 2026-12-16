#include "mesh/reachability/NatTraversal.h"

#include <cstdio>
#include <mutex>
#include <string>

#if defined(PP_MESH_HAS_MINIUPNPC)
#include <miniupnpc.h>
#include <upnpcommands.h>
#endif

namespace pp::mesh {

namespace {

#if defined(PP_MESH_HAS_MINIUPNPC)
std::mutex g_upnp_mutex;
int g_mapped_tcp_external_port = 0;
int g_mapped_udp_external_port = 0;
#endif

UpnpMappingResult TryUpnpPortMapping(int internal_port, int external_port, const char* protocol, uint32_t lease_s) {
  UpnpMappingResult out;
  if (internal_port <= 0 || internal_port > 65535) {
    out.error = "invalid internal port";
    return out;
  }
  if (external_port <= 0) {
    external_port = internal_port;
  }

#if defined(PP_MESH_HAS_MINIUPNPC)
  std::lock_guard lock(g_upnp_mutex);

  UPNPDev* devlist = upnpDiscover(2000, nullptr, nullptr, 0, 0, 2, nullptr);
  if (!devlist) {
    out.error = "UPnP discovery failed";
    return out;
  }

  UPNPUrls urls;
  IGDdatas data;
  // The host's LAN address toward the IGD: the mapping's internal client.
  char lanaddr[64] = {};
  char wanaddr[64] = {};
  const int status = UPNP_GetValidIGD(devlist, &urls, &data, lanaddr, sizeof(lanaddr), wanaddr, sizeof(wanaddr));
  if (status != UPNP_CONNECTED_IGD) {
    // A private WAN address (double NAT) would map a port nobody outside can reach: say so, and the address.
    if (status != UPNP_NO_IGD) {
      FreeUPNPUrls(&urls);
    }
    freeUPNPDevlist(devlist);
    out.igd_found = status == UPNP_PRIVATEIP_IGD;
    if (out.igd_found) {
      out.external_ip = wanaddr;
    }
    out.error = status == UPNP_PRIVATEIP_IGD ? "UPnP IGD has a private WAN address" : "no connected UPnP IGD found";
    return out;
  }
  out.igd_found = true;

  char ext_ip[64] = {};
  if (UPNP_GetExternalIPAddress(urls.controlURL, data.first.servicetype, ext_ip) != UPNPCOMMAND_SUCCESS) {
    ext_ip[0] = '\0';
  }

  char int_port_str[16] = {};
  char ext_port_str[16] = {};
  char lease_str[16] = {};
  snprintf(int_port_str, sizeof(int_port_str), "%d", internal_port);
  snprintf(ext_port_str, sizeof(ext_port_str), "%d", external_port);
  snprintf(lease_str, sizeof(lease_str), "%u", static_cast<unsigned>(lease_s));

  const int map_rc = UPNP_AddPortMapping(urls.controlURL, data.first.servicetype, ext_port_str, int_port_str, lanaddr,
                                         "pp-mesh", protocol, nullptr, lease_str);
  FreeUPNPUrls(&urls);
  freeUPNPDevlist(devlist);

  if (map_rc != UPNPCOMMAND_SUCCESS) {
    out.external_ip = ext_ip;
    out.error = "UPnP AddPortMapping failed";
    return out;
  }

  if (std::string(protocol) == "UDP") {
    g_mapped_udp_external_port = external_port;
  } else {
    g_mapped_tcp_external_port = external_port;
  }
  out.ok = true;
  out.external_ip = ext_ip;
  out.external_port = external_port;
  return out;
#else
  (void)protocol;
  (void)lease_s;
  out.error = "UPnP not available in this build";
  return out;
#endif
}

void ReleaseUpnpPortMapping(int external_port, const char* protocol) {
#if defined(PP_MESH_HAS_MINIUPNPC)
  if (external_port <= 0) {
    return;
  }
  std::lock_guard lock(g_upnp_mutex);

  UPNPDev* devlist = upnpDiscover(1000, nullptr, nullptr, 0, 0, 2, nullptr);
  if (!devlist) {
    return;
  }
  UPNPUrls urls;
  IGDdatas data;
  const int igd_status = UPNP_GetValidIGD(devlist, &urls, &data, nullptr, 0, nullptr, 0);
  if (igd_status == UPNP_NO_IGD) {
    freeUPNPDevlist(devlist);
    return;
  }
  char ext_port_str[16] = {};
  snprintf(ext_port_str, sizeof(ext_port_str), "%d", external_port);
  UPNP_DeletePortMapping(urls.controlURL, data.first.servicetype, ext_port_str, protocol, nullptr);
  FreeUPNPUrls(&urls);
  freeUPNPDevlist(devlist);
  if (std::string(protocol) == "UDP") {
    if (g_mapped_udp_external_port == external_port) {
      g_mapped_udp_external_port = 0;
    }
  } else if (g_mapped_tcp_external_port == external_port) {
    g_mapped_tcp_external_port = 0;
  }
#else
  (void)external_port;
  (void)protocol;
#endif
}

} // namespace

UpnpMappingResult TryUpnpUdpPortMapping(int internal_port, int external_port, uint32_t lease_s) {
  return TryUpnpPortMapping(internal_port, external_port, "UDP", lease_s);
}

UpnpPinholeResult TryUpnpUdpPinhole(const std::string& ipv6, int port, uint32_t lease_s, const std::string& renew_id) {
  UpnpPinholeResult out;
#if defined(PP_MESH_HAS_MINIUPNPC)
  std::lock_guard lock(g_upnp_mutex);
  UPNPDev* devlist = upnpDiscover(2000, nullptr, nullptr, 0, 0, 2, nullptr);
  if (!devlist) {
    out.error = "UPnP discovery failed";
    return out;
  }
  UPNPUrls urls;
  IGDdatas data;
  const int status = UPNP_GetValidIGD(devlist, &urls, &data, nullptr, 0, nullptr, 0);
  freeUPNPDevlist(devlist);
  if (status == UPNP_NO_IGD) {
    out.error = "no UPnP IGD found";
    return out;
  }
  out.igd_found = true;
  if (urls.controlURL_6FC == nullptr || urls.controlURL_6FC[0] == '\0') {
    FreeUPNPUrls(&urls);
    out.error = "UPnP IGD has no IPv6 firewall control";
    return out;
  }
  char lease_str[16] = {};
  char port_str[16] = {};
  snprintf(lease_str, sizeof(lease_str), "%u", static_cast<unsigned>(lease_s));
  snprintf(port_str, sizeof(port_str), "%d", port);
  if (!renew_id.empty() && UPNP_UpdatePinhole(urls.controlURL_6FC, data.IPv6FC.servicetype, renew_id.c_str(),
                                              lease_str) == UPNPCOMMAND_SUCCESS) {
    FreeUPNPUrls(&urls);
    out.ok = true;
    out.unique_id = renew_id;
    return out;
  }
  char unique_id[16] = {};
  // Any remote host and port ("empty" / 0), UDP (17).
  const int rc = UPNP_AddPinhole(urls.controlURL_6FC, data.IPv6FC.servicetype, "", "0", ipv6.c_str(), port_str, "17",
                                 lease_str, unique_id);
  FreeUPNPUrls(&urls);
  if (rc != UPNPCOMMAND_SUCCESS) {
    out.error = "UPnP AddPinhole failed";
    return out;
  }
  out.ok = true;
  out.unique_id = unique_id;
  return out;
#else
  (void)ipv6;
  (void)port;
  (void)lease_s;
  (void)renew_id;
  out.error = "UPnP not available in this build";
  return out;
#endif
}

void ReleaseUpnpUdpPinhole(const std::string& unique_id) {
#if defined(PP_MESH_HAS_MINIUPNPC)
  if (unique_id.empty()) {
    return;
  }
  std::lock_guard lock(g_upnp_mutex);
  UPNPDev* devlist = upnpDiscover(1000, nullptr, nullptr, 0, 0, 2, nullptr);
  if (!devlist) {
    return;
  }
  UPNPUrls urls;
  IGDdatas data;
  const int status = UPNP_GetValidIGD(devlist, &urls, &data, nullptr, 0, nullptr, 0);
  freeUPNPDevlist(devlist);
  if (status == UPNP_NO_IGD) {
    return;
  }
  if (urls.controlURL_6FC != nullptr && urls.controlURL_6FC[0] != '\0') {
    UPNP_DeletePinhole(urls.controlURL_6FC, data.IPv6FC.servicetype, unique_id.c_str());
  }
  FreeUPNPUrls(&urls);
#else
  (void)unique_id;
#endif
}

void ReleaseUpnpUdpPortMapping(int external_port) {
  ReleaseUpnpPortMapping(external_port, "UDP");
}

} // namespace pp::mesh
