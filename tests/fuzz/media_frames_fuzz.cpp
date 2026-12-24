// A media frame as a call's peer or a hop sends it (a live session's media frames, the hop's data lane, a member's reader):
// DecodeMediaDataFrameHeader, DecodeMediaDataFrame (and its extensions), then OpenMediaFrame under a fixed key, as a
// member opens what it receives. A frame that decodes encodes back to bytes that decode to the same frame.

#include "mesh/l4/shared/MediaFrame.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace pp::mesh;
  const std::vector<uint8_t> body(data, data + size);
  (void)DecodeMediaDataFrameHeader(std::span<const uint8_t>(body));
  auto frame = DecodeMediaDataFrame(body);
  if (!frame) {
    return 0;
  }
  static const ByteVector key(32, 0x4d);
  (void)OpenMediaFrame(key, "call-media-sfu|call:fuzz", 1, *frame);
  const std::vector<uint8_t> again = EncodeMediaDataFrame(*frame);
  auto decoded = DecodeMediaDataFrame(again);
  if (!decoded || decoded->seq != frame->seq || decoded->stream_id != frame->stream_id ||
      decoded->channel_id != frame->channel_id || decoded->payload != frame->payload ||
      EncodeMediaDataFrame(*decoded) != again) {
    std::abort(); // a frame that decodes must survive its own encoding
  }
  return 0;
}
