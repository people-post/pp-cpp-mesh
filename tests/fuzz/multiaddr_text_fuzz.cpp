// Multiaddrs as the mesh reads them from rows, records, offers and candidates (one per line): UdpPortFromMultiaddr,
// IpHostFromMultiaddrPrefix, IsUsableAdpListen, and the dial ranking over them all (RankAmpDialMultiaddrs).

#include "mesh/reachability/AmpObservedAddrs.h"
#include "mesh/reachability/Reachability.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace pp::mesh;
  const std::string text(reinterpret_cast<const char*>(data), size);
  std::vector<std::string> lines;
  size_t at = 0;
  while (at <= text.size() && lines.size() < 64) {
    const size_t end = text.find('\n', at);
    lines.push_back(text.substr(at, end == std::string::npos ? std::string::npos : end - at));
    if (end == std::string::npos) {
      break;
    }
    at = end + 1;
  }
  for (const std::string& line : lines) {
    (void)UdpPortFromMultiaddr(line);
    (void)IpHostFromMultiaddrPrefix(line);
    (void)IsUsableAdpListen(line);
  }
  (void)RankAmpDialMultiaddrs(lines);
  return 0;
}
