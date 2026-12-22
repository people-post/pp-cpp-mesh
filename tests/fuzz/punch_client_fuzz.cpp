// What an introducer answers a cold punch (PunchClientCoordinator: DecodePunchResult, DecodePunchSync, candidates).
// support/answered.cpp sets the client up.

#include "support/answered.h"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  pp::mesh::fuzz::AskPunch({data, size});
  return 0;
}
