#include "mesh/reach/DialCut.h"

#include "mesh/host/ChatPeerLinks.h"
#include "mesh/shared/LogKey.h"

#include "amp/link/AdpMultiaddr.h"
#include "common/Logger.h"

#include <algorithm>

namespace pp::mesh {
namespace {

logging::Logger& log() {
  static logging::Logger logger = logging::getLogger("PeerReach");
  return logger;
}

/** `endpoint` with an IPv4 address carried in IPv6 (::ffff:a.b.c.d) read as that IPv4 address. */
pp::adp::IpEndpoint Unmapped(const pp::adp::IpEndpoint& endpoint) {
  const auto& a = endpoint.addr;
  const bool mapped = endpoint.family == pp::adp::IpEndpoint::Family::V6 &&
                      std::all_of(a.begin(), a.begin() + 10, [](const uint8_t b) { return b == 0; }) && a[10] == 0xff &&
                      a[11] == 0xff;
  if (!mapped) {
    return endpoint;
  }
  return pp::adp::IpEndpoint::V4(a[12], a[13], a[14], a[15], endpoint.port);
}

} // namespace

bool CutsDialTo(const pp::adp::IpEndpoint& dialled, const std::vector<std::string>& multiaddrs) {
  const pp::adp::IpEndpoint at = Unmapped(dialled);
  bool any = false;
  for (const std::string& multiaddr : multiaddrs) {
    const auto parsed = pp::amp::ParseAdpMultiaddr(multiaddr);
    if (!parsed) {
      continue;
    }
    if (parsed->IsHostname() || Unmapped(parsed->endpoint) == at) {
      return false;
    }
    any = true;
  }
  return any;
}

bool CutDialNotNamed(IChatPeerLinks& links, const std::string& peer_key, const std::vector<std::string>& multiaddrs) {
  const std::optional<pp::adp::IpEndpoint> dialled = links.InflightDirectDial(peer_key);
  if (!dialled || !CutsDialTo(*dialled, multiaddrs)) {
    return false;
  }
  log().info << "dial cut: a newer record names other addresses peer=" << LogKey(peer_key);
  links.AbortInflightDial(peer_key);
  links.EnsureAssociation(peer_key, [](const auto&) {}); // the fresh dial: its callers join it
  return true;
}

} // namespace pp::mesh
