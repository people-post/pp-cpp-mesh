#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

/**
 * The router mapping's network access (projects/home-reach HR001): where the default routers are, and one UDP
 * request/answer exchange with one of them. Blocking: RouterPortMapper calls it from the mesh's blocking executor.
 */
namespace pp::mesh::router_net {

struct Gateways {
  /** The IPv4 default gateway; empty when none. */
  std::string ipv4;
  /** The IPv6 default router (usually link-local) and its interface index; empty when none. */
  std::string ipv6;
  uint32_t ipv6_scope = 0;
};

/** This machine's default routers (Linux, macOS, Windows; none elsewhere). */
Gateways DiscoverGateways();

/** A UDP socket connected to one router port: only that port's answers reach it. */
class RouterSocket {
public:
  RouterSocket() = default;
  ~RouterSocket();
  RouterSocket(const RouterSocket&) = delete;
  RouterSocket& operator=(const RouterSocket&) = delete;

  /**
   * Connect to `ip`:`port` (`scope` for a link-local IPv6 address), from `bind_ip` when given (an IPv6 pinhole's
   * request must come from the address it opens). False when the address or socket fails.
   */
  bool Open(const std::string& ip, uint32_t scope, uint16_t port, const std::string& bind_ip = {});
  /** This host's address toward the router (the request's source): what PCP calls the client address. */
  const std::string& LocalIp() const { return local_ip_; }

  /**
   * Send `request`, resending at 250 ms and doubling, until an answer `accept` takes or `wait` ends. None on silence,
   * and at once when the router says nothing listens there (ICMP port unreachable).
   */
  std::optional<std::vector<uint8_t>> Exchange(const std::vector<uint8_t>& request, std::chrono::milliseconds wait,
                                               const std::function<bool(const std::vector<uint8_t>&)>& accept);

private:
  void Close();

  intptr_t fd_ = -1;
  std::string local_ip_;
#if defined(_WIN32)
  bool winsock_ = false;
#endif
};

} // namespace pp::mesh::router_net
