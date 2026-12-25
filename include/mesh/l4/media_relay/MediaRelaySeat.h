#pragma once

#include "common/Error.h"
#include "crypto/Secret.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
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

// --- The client's side (docs/contracts/MEDIA_RELAY_SEATS.md) ---------------------------------------------------------

/** What the client asks the caller for one relay: its name alone (a quote), or its name and key (an attach, a rekey). */
enum class MediaRelaySeatAsk : uint8_t { Name, NameAndKey };

/** The caller's answer for one relay. */
struct MediaRelaySeatAnswer {
  MediaRelayName name{};
  /** Set when asked NameAndKey; an answer to NameAndKey without it counts as none. */
  std::optional<MediaRelaySeatKey> seat_key;
};

/**
 * The seat function: the caller's name (and key) at the relay whose PeerId (base58, as the link authenticated it) is
 * the argument; empty: send nothing. Called on the mesh io lane, under the io lock (AttachAsLocalSeat: inline, on its
 * caller's thread, under no mesh lock). It must not block, nor call Detach or AttachAsLocalSeat, nor take a lock its
 * caller ever holds while calling into the mesh. Never called after its request ended, its seat went, or Detach
 * returned. MEDIA_RELAY_SEATS.md § The seat function.
 */
using MediaRelaySeatFn =
    std::function<std::optional<MediaRelaySeatAnswer>(const std::string& relay_peer_id, MediaRelaySeatAsk ask)>;

/** Names one seat the client held: non-zero, never reused in the client's life. */
struct MediaRelaySeatHandle {
  uint64_t value = 0;
  explicit operator bool() const { return value != 0; }
  friend bool operator==(MediaRelaySeatHandle a, MediaRelaySeatHandle b) { return a.value == b.value; }
};

/** How a Rekey ended (MEDIA_RELAY_SEATS.md § Rekey). */
enum class MediaRelayRekey : uint8_t {
  /** The relay answered the seat's `key` ok. */
  Recorded,
  /** The relay refused it, did not answer in kMediaRelayRekeyWait, or the seat's channel ended first. */
  NotRecorded,
  /** That seat is gone: detached, lost, or replaced. */
  NoSeat,
  /** The seat function answered nothing (or no key, or another name): nothing was sent. */
  NoAnswer,
  /** The client is not set up (not started, or stopped). */
  NotAttached,
};

/** How long a Rekey waits for the relay's answer to its `key`. */
inline constexpr std::chrono::milliseconds kMediaRelayRekeyWait{4000};

} // namespace pp::mesh
