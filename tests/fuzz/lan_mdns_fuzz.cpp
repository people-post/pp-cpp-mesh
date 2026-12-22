// An mDNS packet on the LAN (LanMdnsDiscovery::HandlePacket → ParseAnnouncement): anyone on the network can send one.

#include "mesh/reachability/LanMdnsDiscovery.h"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  for (const auto& peer : pp::mesh::LanMdnsDiscovery::ParseAnnouncement(data, size)) {
    (void)pp::mesh::LanMdnsDiscovery::BuildAdpMultiaddr(peer);
  }
  return 0;
}
