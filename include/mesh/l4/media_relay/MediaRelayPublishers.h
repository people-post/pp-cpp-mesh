#pragma once

#include "common/ValueJson.h"

#include <cstddef>
#include <cstdint>
#include <unordered_set>
#include <vector>

namespace pp::mesh {

/**
 * Who publishes in a media relay session (pp-specs contracts/media MEDIA_FRAMES § The media relay's control,
 * `publishers`): told to a participant whose quote offered `publishers: true` by a relay that answered it.
 *
 * A stream joins when the relay forwards the first frame of a new stream id from a participant, and leaves when that
 * participant leaves the session, unless another participant still publishes that id. Right after the attach reply the
 * relay sends the current set (`all`), which replaces what the participant held; then only changes. A participant is
 * never told its own streams. Announcing never changes forwarding: a stream is still taken by subscribing to it.
 */
struct MediaRelayPublishers {
  std::vector<uint32_t> joined;
  std::vector<uint32_t> left;
  /** The full set (in `joined`), replacing what the participant held. */
  bool all = false;
};

/**
 * The relay announces at most this many streams per participant (as the subscriptions' cap): a further stream is not
 * announced, joined or left, and its frames are forwarded as any other.
 */
inline constexpr size_t kMediaRelayMaxAnnouncedStreamsPerParticipant = 64;
/** A `publishers` list holds at most this many ids (a session's participants times their announced streams). */
inline constexpr size_t kMediaRelayMaxPublishersListed = 2048;

/**
 * The `publishers` op (`v`, `op`, `joined` / `left` when not empty, `all` when set). `version`: the control version
 * of the seat it is for (its attach's).
 */
common::Object MediaRelayPublishersToJson(const MediaRelayPublishers& publishers, int version = 1);
/** A `publishers` op's lists: u32 stream ids, at most kMediaRelayMaxPublishersListed each (the rest ignored). */
MediaRelayPublishers MediaRelayPublishersFromJson(const common::Object& json);

/** A publisher that joined or left, as a client tells its owner. */
struct MediaRelayPublisherEvent {
  uint32_t stream_id = 0;
  bool joined = false;
};

/**
 * Apply `publishers` to the set a client holds and say what changed: an `all` replaces it (a left for each stream gone,
 * a joined for each new one), a change joins and leaves what it names. Only real changes: a joined stream already held,
 * or a left one not held, says nothing.
 */
std::vector<MediaRelayPublisherEvent> ApplyMediaRelayPublishers(std::unordered_set<uint32_t>& held,
                                                                const MediaRelayPublishers& publishers);

} // namespace pp::mesh
