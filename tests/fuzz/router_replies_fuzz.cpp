// What the router (or anything on the LAN answering from its address) replies to a port mapping request
// (RouterPortMapper): PCP's MAP response (pcp::DecodeMapResponse) and NAT-PMP's version answer, external address and
// UDP mapping (pcp::IsNatPmpVersionAnswer, natpmp::DecodeExternalAddress, natpmp::DecodeMapUdp).

#include "mesh/reachability/PcpWire.h"

#include <cstddef>
#include <cstdint>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace pp::mesh;
  const std::vector<uint8_t> bytes(data, data + size);
  (void)pcp::DecodeMapResponse(bytes);
  (void)pcp::IsNatPmpVersionAnswer(bytes);
  (void)pcp::natpmp::DecodeExternalAddress(bytes);
  (void)pcp::natpmp::DecodeMapUdp(bytes);
  return 0;
}
