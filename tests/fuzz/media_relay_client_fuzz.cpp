// What a media relay hop answers (MediaRelayClientCoordinator: the quote, the accept, the attach, then the session's
// control frames and, on the data lane (kAnswerSecondLane), media — DecodeMediaDataFrame).
// support/answered.cpp sets the client up.

#include "support/answered.h"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  pp::mesh::fuzz::AskMediaRelay({data, size});
  return 0;
}
