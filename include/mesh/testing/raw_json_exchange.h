#pragma once

#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AmpRuntime.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace pp::mesh::test {

/** What a server answered a hand-written exchange (`RawJsonExchange`). */
struct RawJsonReplies {
  /** The channel opened (false: the peer refused it, or it did not open in time). */
  bool opened = false;
  /** The server's frames, in order. */
  std::vector<std::string> frames;
  /** The server ended the channel. */
  bool closed = false;
};

/**
 * Speak a JSON protocol by hand, as an older or a newer peer would: open `protocol_id` to `peer_key` on `runtime`,
 * send `requests` in order, and collect what the server answers until `want_frames` frames came, the channel ended, or
 * `max_rounds` of `pump` ran. For wire-compatibility tests.
 *
 * For a runtime the test drives by hand: `pump` is its drive, and the calling thread is its one driver. A runtime with
 * a driver of its own (a started MeshHost's AmpDriver) takes RawJsonExchangeOnLane instead: called here, the calling
 * thread would race the driver over the link's state.
 */
RawJsonReplies RawJsonExchange(pp::amp::AmpRuntime& runtime, const std::function<void()>& pump,
                               const std::string& peer_key, const std::string& protocol_id,
                               const std::vector<std::string>& requests, size_t want_frames = 1,
                               size_t max_rounds = 2000,
                               pp::amp::ChannelPolicy policy = pp::amp::ControlJsonChannelPolicy());

/**
 * RawJsonExchange for a runtime with a driver of its own (a started MeshHost's AmpDriver): each of the runtime's calls
 * is posted to its io lane, the replies are gathered there, and the calling thread only waits, for at most `within`.
 * The channel is closed on the lane too, before it returns.
 */
RawJsonReplies RawJsonExchangeOnLane(pp::amp::AmpRuntime& runtime, const std::string& peer_key,
                                     const std::string& protocol_id, const std::vector<std::string>& requests,
                                     size_t want_frames = 1,
                                     std::chrono::milliseconds within = std::chrono::seconds(10),
                                     pp::amp::ChannelPolicy policy = pp::amp::ControlJsonChannelPolicy());

} // namespace pp::mesh::test
