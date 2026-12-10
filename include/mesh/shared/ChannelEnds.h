#pragma once

#include "amp/L3/Types.h"

namespace pp::mesh {

/**
 * A channel's closed callback's argument as Amp's `ChannelEnd` (docs/HOST_API.md § v8): the mesh reads why a channel
 * ended only through this, never by the reason's text. Amp v7.x hands a `const char*` (DescribeChannelEnd reads it);
 * v8 hands the `ChannelEnd` itself. The mesh's closed callbacks take `const auto&` and call this, so the change is
 * this header's alone.
 */
inline pp::amp::ChannelEnd AsChannelEnd(const pp::amp::ChannelEnd& end) {
  return end;
}
inline pp::amp::ChannelEnd AsChannelEnd(const char* reason) {
  return pp::amp::DescribeChannelEnd(reason);
}

/** The peer ended it (its CLOSE or RESET), not this side, the link or a timeout. */
inline bool EndedByPeer(const pp::amp::ChannelEnd& end) {
  return end.reason == pp::amp::ChannelEndReason::PeerClosed || end.reason == pp::amp::ChannelEndReason::PeerReset;
}

/** A name for logs and failure messages: Amp's own reason texts. */
inline const char* ChannelEndName(const pp::amp::ChannelEnd& end) {
  using R = pp::amp::ChannelEndReason;
  switch (end.reason) {
    case R::Closed:
      return "close";
    case R::Reset:
      return "reset";
    case R::PeerClosed:
      return "peer_close";
    case R::PeerReset:
      return "peer_reset";
    case R::OpenRefused:
      return "open rejected";
    case R::OpenRefusedNoHandler:
      return "open rejected: no handler";
    case R::ReadTimeout:
      return "read-timeout";
    case R::BadMessage:
      return "bad-message";
    case R::UnknownFrameType:
      return "unknown-frame-type";
    case R::WriteFailed:
      return "write_failed";
    case R::LinkDropped:
      return "link-dropped";
    case R::MuxDestroyed:
      return "mux-destroyed";
    case R::Other:
      return "other";
  }
  return "other";
}

} // namespace pp::mesh
