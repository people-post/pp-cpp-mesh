#include "mesh/reachability/RouterNet.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <net/route.h>
#include <sys/sysctl.h>
#endif
#endif

#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>

namespace pp::mesh::router_net {

namespace {

using Clock = std::chrono::steady_clock;

#if defined(_WIN32)
using SocketHandle = SOCKET;
constexpr SocketHandle kNoSocket = INVALID_SOCKET;
#else
using SocketHandle = int;
constexpr SocketHandle kNoSocket = -1;
#endif

std::string Ntop(const sockaddr* sa) {
  char buf[INET6_ADDRSTRLEN] = {};
  if (sa->sa_family == AF_INET) {
    inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(sa)->sin_addr, buf, sizeof(buf));
  } else if (sa->sa_family == AF_INET6) {
    inet_ntop(AF_INET6, &reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr, buf, sizeof(buf));
  }
  return buf;
}

#if defined(__linux__)
/** /proc/net/route: the lowest-metric default route's gateway (hex, in network byte order as the host prints it). */
std::string LinuxIpv4Gateway() {
  std::ifstream in("/proc/net/route");
  std::string line;
  std::getline(in, line); // header
  std::string best;
  unsigned long best_metric = std::numeric_limits<unsigned long>::max();
  while (std::getline(in, line)) {
    std::istringstream fields(line);
    std::string iface, dest, gateway;
    unsigned long flags = 0, refcnt = 0, use = 0, metric = 0;
    if (!(fields >> iface >> dest >> gateway >> std::hex >> flags >> std::dec >> refcnt >> use >> metric)) {
      continue;
    }
    if (dest != "00000000" || (flags & 0x2) == 0 || metric >= best_metric) { // RTF_GATEWAY
      continue;
    }
    in_addr addr{};
    addr.s_addr = static_cast<uint32_t>(std::stoul(gateway, nullptr, 16));
    char buf[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &addr, buf, sizeof(buf));
    best = buf;
    best_metric = metric;
  }
  return best;
}

/** /proc/net/ipv6_route: the lowest-metric ::/0 route with a next hop. */
void LinuxIpv6Gateway(Gateways& out) {
  std::ifstream in("/proc/net/ipv6_route");
  std::string line;
  unsigned long best_metric = std::numeric_limits<unsigned long>::max();
  while (std::getline(in, line)) {
    std::istringstream fields(line);
    std::string dest, dest_len, src, src_len, next_hop, metric_hex, refcnt, use, flags, iface;
    if (!(fields >> dest >> dest_len >> src >> src_len >> next_hop >> metric_hex >> refcnt >> use >> flags >> iface)) {
      continue;
    }
    if (dest != std::string(32, '0') || dest_len != "00" || next_hop == std::string(32, '0') || iface == "lo") {
      continue;
    }
    const unsigned long metric = std::stoul(metric_hex, nullptr, 16);
    if (metric >= best_metric) {
      continue;
    }
    in6_addr addr{};
    for (size_t i = 0; i < 16; ++i) {
      addr.s6_addr[i] = static_cast<uint8_t>(std::stoul(next_hop.substr(2 * i, 2), nullptr, 16));
    }
    char buf[INET6_ADDRSTRLEN] = {};
    inet_ntop(AF_INET6, &addr, buf, sizeof(buf));
    out.ipv6 = buf;
    out.ipv6_scope = if_nametoindex(iface.c_str());
    best_metric = metric;
  }
}
#endif

#if defined(__APPLE__)
/** The routing table's default route for `family` (sysctl NET_RT_FLAGS, RTF_GATEWAY). */
void AppleGateway(int family, Gateways& out) {
  int mib[6] = {CTL_NET, PF_ROUTE, 0, family, NET_RT_FLAGS, RTF_GATEWAY};
  size_t len = 0;
  if (sysctl(mib, 6, nullptr, &len, nullptr, 0) != 0 || len == 0) {
    return;
  }
  std::vector<char> buf(len);
  if (sysctl(mib, 6, buf.data(), &len, nullptr, 0) != 0) {
    return;
  }
  const auto round_up = [](size_t n) { return n > 0 ? (1 + ((n - 1) | (sizeof(uint32_t) - 1))) : sizeof(uint32_t); };
  for (size_t at = 0; at + sizeof(rt_msghdr) <= len;) {
    const auto* rtm = reinterpret_cast<const rt_msghdr*>(buf.data() + at);
    if (rtm->rtm_msglen == 0) {
      break;
    }
    const sockaddr* addrs[RTAX_MAX] = {};
    const char* sa_at = reinterpret_cast<const char*>(rtm + 1);
    for (int i = 0; i < RTAX_MAX; ++i) {
      if ((rtm->rtm_addrs & (1 << i)) != 0) {
        const auto* sa = reinterpret_cast<const sockaddr*>(sa_at);
        addrs[i] = sa;
        sa_at += round_up(sa->sa_len);
      }
    }
    at += rtm->rtm_msglen;
    const sockaddr* dst = addrs[RTAX_DST];
    const sockaddr* gw = addrs[RTAX_GATEWAY];
    const sockaddr* mask = addrs[RTAX_NETMASK];
    if (dst == nullptr || gw == nullptr || dst->sa_family != family || gw->sa_family != family) {
      continue;
    }
    bool default_route = false;
    if (family == AF_INET) {
      default_route = reinterpret_cast<const sockaddr_in*>(dst)->sin_addr.s_addr == 0 &&
                      (mask == nullptr || mask->sa_len == 0 ||
                       (mask->sa_len >= sizeof(sockaddr_in) &&
                        reinterpret_cast<const sockaddr_in*>(mask)->sin_addr.s_addr == 0));
    } else {
      const auto& d6 = reinterpret_cast<const sockaddr_in6*>(dst)->sin6_addr;
      default_route = IN6_IS_ADDR_UNSPECIFIED(&d6) && (mask == nullptr || mask->sa_len == 0 ||
                                                       (mask->sa_len >= sizeof(sockaddr_in6) &&
                                                        IN6_IS_ADDR_UNSPECIFIED(
                                                            &reinterpret_cast<const sockaddr_in6*>(mask)->sin6_addr)));
    }
    if (!default_route) {
      continue;
    }
    if (family == AF_INET) {
      out.ipv4 = Ntop(gw);
    } else {
      sockaddr_in6 gw6 = *reinterpret_cast<const sockaddr_in6*>(gw);
      if (IN6_IS_ADDR_LINKLOCAL(&gw6.sin6_addr)) {
        gw6.sin6_addr.s6_addr[2] = 0; // KAME embeds the scope here
        gw6.sin6_addr.s6_addr[3] = 0;
      }
      out.ipv6 = Ntop(reinterpret_cast<const sockaddr*>(&gw6));
      out.ipv6_scope = rtm->rtm_index;
    }
    return;
  }
}
#endif

#if defined(_WIN32)
void WindowsGateways(Gateways& out) {
  PMIB_IPFORWARD_TABLE2 table = nullptr;
  if (GetIpForwardTable2(AF_UNSPEC, &table) != NO_ERROR || table == nullptr) {
    return;
  }
  ULONG best4 = std::numeric_limits<ULONG>::max();
  ULONG best6 = std::numeric_limits<ULONG>::max();
  for (ULONG i = 0; i < table->NumEntries; ++i) {
    const MIB_IPFORWARD_ROW2& row = table->Table[i];
    if (row.DestinationPrefix.PrefixLength != 0) {
      continue;
    }
    const SOCKADDR_INET& hop = row.NextHop;
    if (hop.si_family == AF_INET && hop.Ipv4.sin_addr.s_addr != 0 && row.Metric < best4) {
      out.ipv4 = Ntop(reinterpret_cast<const sockaddr*>(&hop.Ipv4));
      best4 = row.Metric;
    } else if (hop.si_family == AF_INET6 && !IN6_IS_ADDR_UNSPECIFIED(&hop.Ipv6.sin6_addr) && row.Metric < best6) {
      out.ipv6 = Ntop(reinterpret_cast<const sockaddr*>(&hop.Ipv6));
      out.ipv6_scope = row.InterfaceIndex;
      best6 = row.Metric;
    }
  }
  FreeMibTable(table);
}
#endif

void CloseSocket(SocketHandle fd) {
#if defined(_WIN32)
  closesocket(fd);
#else
  close(fd);
#endif
}

/** The router says nothing listens on that port (an ICMP port unreachable, reported on the connected socket). */
bool Refused() {
#if defined(_WIN32)
  const int err = WSAGetLastError();
  return err == WSAECONNRESET || err == WSAECONNREFUSED;
#else
  return errno == ECONNREFUSED;
#endif
}

} // namespace

Gateways DiscoverGateways() {
  Gateways out;
#if defined(__linux__)
  out.ipv4 = LinuxIpv4Gateway();
  LinuxIpv6Gateway(out);
#elif defined(__APPLE__)
  AppleGateway(AF_INET, out);
  AppleGateway(AF_INET6, out);
#elif defined(_WIN32)
  WindowsGateways(out);
#endif
  return out;
}

RouterSocket::~RouterSocket() {
  Close();
}

void RouterSocket::Close() {
  if (fd_ != -1) {
    CloseSocket(static_cast<SocketHandle>(fd_));
    fd_ = -1;
  }
#if defined(_WIN32)
  if (winsock_) {
    WSACleanup();
    winsock_ = false;
  }
#endif
}

bool RouterSocket::Open(const std::string& ip, uint32_t scope, uint16_t port, const std::string& bind_ip) {
  Close();
#if defined(_WIN32)
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
    return false;
  }
  winsock_ = true;
#endif
  sockaddr_storage peer{};
  socklen_t peer_len = 0;
  if (ip.find(':') == std::string::npos) {
    auto* v4 = reinterpret_cast<sockaddr_in*>(&peer);
    v4->sin_family = AF_INET;
    v4->sin_port = htons(port);
    if (inet_pton(AF_INET, ip.c_str(), &v4->sin_addr) != 1) {
      return false;
    }
    peer_len = sizeof(sockaddr_in);
  } else {
    auto* v6 = reinterpret_cast<sockaddr_in6*>(&peer);
    v6->sin6_family = AF_INET6;
    v6->sin6_port = htons(port);
    v6->sin6_scope_id = scope;
    if (inet_pton(AF_INET6, ip.c_str(), &v6->sin6_addr) != 1) {
      return false;
    }
    peer_len = sizeof(sockaddr_in6);
  }
  const SocketHandle fd = socket(peer.ss_family, SOCK_DGRAM, IPPROTO_UDP);
  if (fd == kNoSocket) {
    return false;
  }
  fd_ = static_cast<intptr_t>(fd);
  if (!bind_ip.empty()) {
    sockaddr_storage local{};
    socklen_t local_len = 0;
    if (peer.ss_family == AF_INET6) {
      auto* v6 = reinterpret_cast<sockaddr_in6*>(&local);
      v6->sin6_family = AF_INET6;
      local_len = sizeof(sockaddr_in6);
      if (inet_pton(AF_INET6, bind_ip.c_str(), &v6->sin6_addr) != 1) {
        Close();
        return false;
      }
    } else {
      auto* v4 = reinterpret_cast<sockaddr_in*>(&local);
      v4->sin_family = AF_INET;
      local_len = sizeof(sockaddr_in);
      if (inet_pton(AF_INET, bind_ip.c_str(), &v4->sin_addr) != 1) {
        Close();
        return false;
      }
    }
    if (bind(fd, reinterpret_cast<const sockaddr*>(&local), local_len) != 0) {
      Close();
      return false;
    }
  }
  if (connect(fd, reinterpret_cast<const sockaddr*>(&peer), peer_len) != 0) {
    Close();
    return false;
  }
  sockaddr_storage local{};
  socklen_t local_len = sizeof(local);
  if (getsockname(fd, reinterpret_cast<sockaddr*>(&local), &local_len) != 0) {
    Close();
    return false;
  }
  local_ip_ = Ntop(reinterpret_cast<const sockaddr*>(&local));
  return true;
}

std::optional<std::vector<uint8_t>> RouterSocket::Exchange(
    const std::vector<uint8_t>& request, const std::chrono::milliseconds wait,
    const std::function<bool(const std::vector<uint8_t>&)>& accept) {
  if (fd_ == -1) {
    return std::nullopt;
  }
  const auto fd = static_cast<SocketHandle>(fd_);
  const auto deadline = Clock::now() + wait;
  auto next_send = Clock::now();
  auto interval = std::chrono::milliseconds(250);
  std::vector<uint8_t> answer(1100);
  for (;;) {
    auto now = Clock::now();
    if (now >= deadline) {
      return std::nullopt;
    }
    if (now >= next_send) {
      if (send(fd, reinterpret_cast<const char*>(request.data()), static_cast<int>(request.size()), 0) < 0 &&
          Refused()) {
        return std::nullopt;
      }
      next_send = now + interval;
      interval *= 2;
    }
    const auto until = next_send < deadline ? next_send : deadline;
    const int timeout_ms =
        static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(until - now).count()) + 1;
#if defined(_WIN32)
    WSAPOLLFD pfd{fd, POLLRDNORM, 0};
    const int ready = WSAPoll(&pfd, 1, timeout_ms);
#else
    pollfd pfd{fd, POLLIN, 0};
    const int ready = poll(&pfd, 1, timeout_ms);
#endif
    if (ready <= 0) {
      continue;
    }
    const auto got = recv(fd, reinterpret_cast<char*>(answer.data()), static_cast<int>(answer.size()), 0);
    if (got < 0) {
      if (Refused()) {
        return std::nullopt;
      }
      continue;
    }
    std::vector<uint8_t> bytes(answer.begin(), answer.begin() + got);
    if (accept(bytes)) {
      return bytes;
    }
  }
}

} // namespace pp::mesh::router_net
