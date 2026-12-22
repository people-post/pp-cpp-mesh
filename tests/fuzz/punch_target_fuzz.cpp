// What a punch target answers its introducer (PunchServer::RunIntroducerConnect: DecodePunchCandidates, a result):
// B introduces A to A, and A's answers are the records.
// support/answered.cpp sets the client up.

#include "support/answered.h"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  pp::mesh::fuzz::AskPunchTarget({data, size});
  return 0;
}
