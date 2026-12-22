// What a call's peer sends on the live paths' control lane (LivePaths' OnControlFrame): DecodeLivePathMessage —
// heartbeats, migrate and its ack, release, bye — through common::TryParseObject.

#include "mesh/live/LivePathMessages.h"

#include <cstddef>
#include <cstdint>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  (void)pp::mesh::DecodeLivePathMessage(std::string(reinterpret_cast<const char*>(data), size));
  return 0;
}
