// What a seed answers a dial-back probe (DialBackClient::ProbeAsync: the verdict, the dialed and observed addresses).
// support/answered.cpp sets the client up.

#include "support/answered.h"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  pp::mesh::fuzz::AskDialBack({data, size});
  return 0;
}
