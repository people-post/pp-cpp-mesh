// The media relay as a hop serves it to anyone who opens the channels (MediaRelayServer): a record on the first lane
// is a control frame — quote, accept, attach, a participant's subscribe / unsubscribe / detach — through
// common::TryParseObject; one on the second lane (kSpeakSecondLane) is a frame on the data lane
// (DecodeMediaDataFrameHeader, the session's forwarding).
// support/served.cpp sets the server up.

#include "support/served.h"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  (void)pp::mesh::fuzz::ServeMediaRelay({data, size});
  return 0;
}
