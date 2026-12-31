#pragma once

#include "mesh/reachability/PcpWire.h"
#include "mesh/reachability/Reachability.h"
#include "mesh/reachability/RouterNet.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

namespace pp::mesh {

struct RouterMapRequest {
  /** The Amp UDP port to map. */
  uint16_t internal_port = 0;
  /** This host's global IPv6 address to open a firewall pinhole for; empty: none. */
  std::string global_ipv6;
  /** The lifetime asked for (s); the climb renews before half of what the router grants. */
  uint32_t lifetime_s = 7200;
  /**
   * An external port not to ask for: the one the router's NAT already gives this host's conversation with the seed. A
   * dial-back from the seed to that port passes through the NAT's own state, mapping or not, and proves nothing.
   */
  uint16_t avoid_external_port = 0;
  /** How long each of PCP / NAT-PMP waits for the router (UPnP's discovery has its own ~2 s). */
  std::chrono::milliseconds wait{2000};
};

/** How RouterPortMapper reaches its routers: where they are, which port they serve, whether UPnP is asked. */
struct RouterMapperDeps {
  std::function<router_net::Gateways()> discover = router_net::DiscoverGateways;
  uint16_t server_port = pcp::kServerPort;
  /** Ask UPnP-IGD after PCP / NAT-PMP (built with PP_MESH_WITH_UPNP; tests turn it off). */
  bool upnp = true;
};

/**
 * The router mapping (projects/home-reach HR001, HR006): it holds at most one IPv4 mapping and one IPv6 pinhole for
 * the Amp port, asks PCP, then NAT-PMP when the router answers PCP in NAT-PMP's version, then UPnP-IGD; renews what it
 * holds on the next Map (the same nonce, the same router); deletes it on Release. One state, used from one thread at a
 * time (the climb's blocking step): blocking calls, a few seconds at most.
 */
class RouterPortMapper {
public:
  explicit RouterPortMapper(RouterMapperDeps deps = {});
  ~RouterPortMapper() = default;
  RouterPortMapper(const RouterPortMapper&) = delete;
  RouterPortMapper& operator=(const RouterPortMapper&) = delete;

  /**
   * Map, or renew what it holds; the signals say what held and why not. A changed router drops the old mapping; a
   * changed internal port (the socket reopened on another) deletes it first.
   */
  RouterMappingSignals Map(const RouterMapRequest& request);
  /** Delete the mapping and the pinhole (best effort, ~0.5 s per protocol held). */
  void Release();
  bool Holds() const;

private:
  struct Held {
    RouterMappingProtocol protocol = RouterMappingProtocol::None;
    std::string router;
    uint32_t scope = 0;
    pcp::Nonce nonce{};
    std::string client_ip;
    uint16_t internal_port = 0;
    uint16_t external_port = 0;
    std::string external_ip;
    /** UPnP pinhole id. */
    std::string unique_id;
  };

  void MapIpv4(const router_net::Gateways& gateways, const RouterMapRequest& request, RouterMappingSignals& out);
  void MapIpv6(const router_net::Gateways& gateways, const RouterMapRequest& request, RouterMappingSignals& out);
  /** One PCP MAP exchange; `natpmp_answer` set when the router answered in NAT-PMP's version. */
  std::optional<pcp::MapResponse> PcpMap(router_net::RouterSocket& socket, const pcp::MapRequest& request,
                                         std::chrono::milliseconds wait, bool& natpmp_answer);
  void ReleaseHeld(Held& held, bool ipv6);
  /** The external port to ask for: the one held when renewing, else the internal port unless it is to be avoided. */
  static uint16_t Suggested(const RouterMapRequest& request, const Held& held, RouterMappingProtocol protocol);

  RouterMapperDeps deps_;
  Held v4_;
  Held v6_;
};

} // namespace pp::mesh
