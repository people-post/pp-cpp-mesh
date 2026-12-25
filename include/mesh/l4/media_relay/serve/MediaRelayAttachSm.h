#pragma once

#include "mesh/l4/media_relay/MediaRelayTypes.h"

#include <string>
#include <vector>

namespace pp::mesh {

/**
 * Per-inbound-stream attach handshake SM. HostSession stays a map object; this only sequences quote → accept → attach.
 */
struct MediaRelayAttachSm {
  MediaRelayAttachPhase phase = MediaRelayAttachPhase::Control;
  std::string remote;
  /** The session's name here (its wire text): from a v2 message's `name`, or a v1 message's `call_id` named here. */
  std::string call_id;
  /** The control version its last message spoke (1 or 2): its replies speak it. */
  int version = 1;
  std::string accepted_quote_id;
  std::string session_token;
  /** The video levels agreed in the accepted quote; the participant carries them. */
  std::vector<uint8_t> video_levels;
  /** The accepted quote carries the participant's data channels. */
  bool data = false;
  /** The accepted quote tells the participant who publishes in its session. */
  bool publishers = false;

  void SetPhase(MediaRelayAttachPhase next, MediaRelayAttachEvent ev);
  /** Sole legal attach-phase transition entry for one inbound control stream. */
  bool Apply(MediaRelayAttachEvent ev);
};

} // namespace pp::mesh
