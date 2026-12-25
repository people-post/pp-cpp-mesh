#pragma once

#include "common/Error.h"
#include "crypto/Secret.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace pp::mesh {

/**
 * A seat's name and key at a media relay (control v2; pp-specs contracts/media/MEDIA_FRAMES.md § Seats and keys). A
 * seat's client derives both, for one relay at a time; the relay keeps a key's id, never the key:
 *
 *   name   = HKDF(salt "pp-mesh media-relay name v2", ikm session_id, info lp(peer)) → 16 bytes
 *   key_id = SHA-256("pp-mesh media-relay key id v2" || seat_key), its first 16 bytes
 *
 * `peer` is the relay's PeerId in text (base58btc ASCII); lp(x) is x's length as a u16 big-endian, then x.
 */
inline constexpr size_t kMediaRelayNameBytes = 16;
inline constexpr size_t kMediaRelaySeatKeyBytes = 32;
inline constexpr size_t kMediaRelayKeyIdBytes = 16;

/** A session's name at one relay: it stands for the session there, and tells nothing of its id. */
using MediaRelayName = std::array<uint8_t, kMediaRelayNameBytes>;
/** What a relay keeps of a seat key: its id, never the key. */
using MediaRelayKeyId = std::array<uint8_t, kMediaRelayKeyIdBytes>;
/** A seat's key at one relay, sent only to that relay. */
using MediaRelaySeatKey = crypto::SecretArray<kMediaRelaySeatKeyBytes>;

/**
 * The session's name at `relay_peer_id`, for the relay's own use: an older seat (control v1) names its session by its
 * id, and the relay seats it under the name it has here, beside the newer seats of the same session. Refused for an
 * empty session id or a PeerId empty or over 65535 bytes.
 */
Roe<MediaRelayName> MediaRelayNameAt(std::string_view session_id, std::string_view relay_peer_id);

/** The id a relay keeps for `seat_key`. */
MediaRelayKeyId MediaRelayKeyIdOf(const MediaRelaySeatKey& seat_key);

/** `name` as the wire carries it: base64url, no padding. */
std::string MediaRelayNameText(const MediaRelayName& name);
/** A wire name back: refused unless it is base64url of exactly kMediaRelayNameBytes. */
Roe<MediaRelayName> MediaRelayNameFromText(const std::string& text);

/** `seat_key` as the wire carries it: base64url, no padding. The text is a key: the caller wipes it (WipeWhole). */
std::string MediaRelaySeatKeyText(const MediaRelaySeatKey& seat_key);
/** A wire seat key back, its decoded bytes wiped: refused unless base64url of exactly kMediaRelaySeatKeyBytes. */
Roe<MediaRelaySeatKey> MediaRelaySeatKeyFromText(const std::string& text);

} // namespace pp::mesh
