#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace pp::mesh {

/**
 * The path messages of a call's control channel (`/pp/realtime/1.0.0`, class RealtimeControl): JSON v1, byte for byte
 * as the call layer writes them (no wire change), so a call between an app on the call layer's coordinator and one
 * on the mesh's live paths still moves, keeps and releases its paths. The live paths handle these types and pass every
 * other message on the channel (the call's own: hello, hello_ack, bye, …) up unread.
 */
enum class LivePathMessageType : uint8_t {
  /** Not a path message (the caller's own, or unknown): passed up. */
  Other,
  /** A heartbeat; `active` when sent on the sender's active path. */
  Heartbeat,
  /** Move the call onto the new path (first message of a new control channel). */
  Migrate,
  /** Keep the new path as the call's standby (first message of a new control channel). */
  PathAdd,
  /** The answer to Migrate / PathAdd. */
  MigrateAck,
  /** The driver releases the path the call left. */
  PathRelease,
  PathReleaseAck,
};

struct LivePathMessage {
  LivePathMessageType type = LivePathMessageType::Other;
  /** Migrate / PathAdd: the call (the path set's tag). */
  std::string call_id;
  /** Migrate / PathAdd: 0 when absent. */
  uint32_t media_epoch = 0;
  uint32_t path_gen = 0;
  /** Acks. `error`: the peer's words, decoded as one safe line (LogOutsideText). */
  bool ok = false;
  std::string error;
  /** Heartbeat. */
  bool active = false;
};

/** None when `json` is not a JSON object (dropped); a type that is no path message decodes as Other. */
std::optional<LivePathMessage> DecodeLivePathMessage(const std::string& json);

const std::string& EncodeLivePathHeartbeat(bool active);
/** `standby_only`: path_add instead of migrate. */
std::string EncodeLivePathMigrate(const std::string& call_id, uint32_t media_epoch, uint32_t path_gen,
                                  bool standby_only);
std::string EncodeLivePathMigrateAck(bool ok, uint32_t path_gen, const std::string& error = {});
/** `ack`: path_release_ack instead of path_release. */
std::string EncodeLivePathRelease(bool ack, uint32_t path_gen);
/** The call's `bye`, which `LivePathSet::Close(say_bye)` sends ahead of the close. */
const std::string& EncodeLivePathBye();

} // namespace pp::mesh
