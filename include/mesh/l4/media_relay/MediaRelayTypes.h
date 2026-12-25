#pragma once

#include "mesh/types/MediaChannel.h"

#include "mesh/types/MeshConfigTypes.h"
#include "mesh/types/RelayScope.h"
#include "common/Error.h"
#include "mesh/l4/media_relay/MediaRelaySeat.h"
#include "mesh/l4/shared/L4ProtocolIds.h"
#include "mesh/l4/shared/MediaFrame.h"
#include "mesh/l4/shared/RelayAdmission.h"
#include <cstdint>
#include <optional>
#include <functional>
#include <string>
#include <unordered_set>
#include <vector>

namespace pp::mesh {

/** Host load limits (also documented in HOST_RECEIVE_POLICY). */
inline constexpr size_t kMediaRelayMaxHostSessions = 4;
inline constexpr size_t kMediaRelayMaxParticipantsPerSession = 8;
/**
 * What any media relay serves at most — a seed relays many people's calls, so far above a desktop's budget; they stop a
 * dialer from growing the relay without bound.
 */
inline constexpr size_t kMediaRelayServeMaxSessions = 512;
/** The relay's participants bound (MEDIA_FRAMES `P`): a key current for seats of this many peers takes no further one. */
inline constexpr size_t kMediaRelayServeMaxParticipants = 32;
/** Seats a session's name holds at most (`4 × P`); past that an attach is refused `busy`. */
inline constexpr size_t kMediaRelaySeatsPerName = 4 * kMediaRelayServeMaxParticipants;
/** Seats one peer holds under a name at most: a further attach from it replaces its oldest. */
inline constexpr size_t kMediaRelaySeatsPerPeer = 2;
inline constexpr size_t kMediaRelayMaxSubscriptionsPerParticipant = 64;

/** Per-inbound-stream control/attach phases. */
enum class MediaRelayAttachPhase {
  Control = 0,
  Quoted,
  Accepted,
  Attaching,
  Attached,
  Rejected,
  Closed,
};

enum class MediaRelayAttachEvent {
  StreamOpened = 0,
  OpQuote,
  OpAccept,
  OpAttach,
  OpUnsupported,
  AdmitFail,
  AttachOk,
  AttachFail,
  Cancel,
};

const char* MediaRelayAttachPhaseName(MediaRelayAttachPhase phase);
const char* MediaRelayAttachEventName(MediaRelayAttachEvent ev);

/** Client outbound attach phases (phone→hop AcceptAndAttach). */
enum class MediaRelayClientPhase {
  Idle = 0,
  Dialing,
  Accepting,
  Attaching,
  Attached,
  Detaching,
};

enum class MediaRelayClientEvent {
  AttachRequested = 0,
  OpenStreamOk,
  OpenStreamFail,
  AcceptOk,
  AcceptFail,
  AttachOk,
  AttachFail,
  DetachRequested,
  AttachTimeout,
  DuplexLost,
  AttachSuperseded,
};

const char* MediaRelayClientPhaseName(MediaRelayClientPhase phase);
const char* MediaRelayClientEventName(MediaRelayClientEvent ev);

struct MediaRelayQuoteRequest {
  /** Opaque session id (a call id today). Serialized as the JSON field "call_id" (wire unchanged). */
  std::string session_id;
  int participants = 1;
  int64_t want_up_bps = 0;
  int64_t want_down_bps = 0;
  /**
   * Offer: video levels this participant can publish, and how many at once. Calls publish the
   * default level; receive-only participants (broadcast viewers) offer none.
   */
  std::vector<uint8_t> video_levels{kDefaultVideoLevel};
  int video_parallel = 1;
  /** Offer: this participant uses data channels (the data track, pp-specs traffic-classes TC009); sent as `data`. */
  bool data = false;
  /** Offer: tell this participant who publishes in its session (MediaRelayPublishers.h); sent as `publishers`. */
  bool publishers = false;
  /**
   * Set: a keyed quote (control v2, docs/contracts/MEDIA_RELAY_SEATS.md): the relay is told the session's name there,
   * which this function gives, and never `session_id`.
   */
  MediaRelaySeatFn seat;
  /**
   * With `seat`: set, a relay serving only control v1 is quoted as before under this id (the quote says
   * `seat_version` 1); unset, such a relay fails the quote VersionMismatch. Never sent to a relay serving v2.
   */
  std::optional<std::string> v1_session_id;
};

struct MediaRelayQuote {
  bool ok = false;
  /** Not ok: the hop's words, decoded as one safe line (LogOutsideText). */
  std::string error;
  std::string quote_id;
  int64_t a_up_bps = 0;
  int64_t a_down_bps = 0;
  int64_t b_up_bps = 0;
  int64_t b_down_bps = 0;
  std::string pricing_mode = "volunteer";
  double rate = 0.0;
  int64_t ceiling_bytes = 0;
  double ceiling_amount = 0.0;
  /** Answer: the video levels the relay carries for this participant (ascending). */
  std::vector<uint8_t> video_levels;
  /** Answer: the relay carries this participant's data channels (`data`; a relay before it never says so). */
  bool data = false;
  /**
   * Answer: the relay tells this participant who publishes in its session (`publishers`; a relay before it never says
   * so, and sends none: a client must not wait for one).
   */
  bool publishers = false;
  /** The control version the quote was served at: 2 a keyed quote, 1 an older one (or a keyed one's v1 fallback). */
  int seat_version = 1;
  /** A keyed quote (seat_version 2): the session's name at that relay, which its attach must name again. */
  std::optional<MediaRelayName> seat_name;
};

struct MediaRelayAttachResult {
  bool ok = false;
  std::string error;
  std::string session_token;
  /** A seat attach (StartSeatAttach, AttachAsLocalSeat): the seat taken, for Rekey. */
  MediaRelaySeatHandle seat{};
};

/**
 * What a media relay's quote offers (pp-specs mesh-node-boundary MB005; v13.11): pushed by its host
 * (MeshHost::SetMediaRelayTerms), the product's policy — the mesh only states it in the quote. The defaults are the quote
 * every relay gave before. No mode: the quote's label is the rate's (0: "volunteer", else "paid").
 */
struct MediaRelayTerms {
  /** Price per unit the protocol bills in; 0: free. */
  double rate = 0.0;
  /** The most a session is billed for: bytes, and an amount (0: none). */
  int64_t ceiling_bytes = 50'000'000;
  double ceiling_amount = 0.0;
  /** The bandwidth the quote states for a participant (a request may ask for less) and for the session. */
  int64_t user_up_bps = 500'000;
  int64_t user_down_bps = 2'000'000;
  int64_t session_up_bps = 4'000'000;
  int64_t session_down_bps = 8'000'000;
};

/** What a per-quote hook is told of the quote it may price (MeshHost::SetMediaRelayQuoteHook). */
struct MediaRelayQuoteContext {
  /** The asker's PeerId (its link's, authenticated). */
  std::string peer_id;
  /**
   * The session's name at this relay, as the wire writes it (MediaRelayNameText): a relay never learns a session's id.
   * An older seat's quote (control v1) names its session by its id, which the relay names the same way.
   */
  std::string session_id;
  int participants = 1;
  int64_t want_up_bps = 0;
  int64_t want_down_bps = 0;
};

/**
 * Terms for one quote (contacts free, strangers at a rate …), or none for the pushed terms. On the io lane, at each quote:
 * it must not block, and must not call back into the mesh (read a snapshot the host pushed).
 */
using MediaRelayQuoteHook = std::function<std::optional<MediaRelayTerms>(const MediaRelayQuoteContext& context)>;

struct MediaRelayAdmissionPolicy {
  RelayScopeMask serve_scope_mask = kRelayScopeVolunteerServe;
  std::unordered_set<std::string> contact_peer_ids;
  /** Whom it serves beyond its contacts (v13.11; RelayAdmission.h); none: the Public bit, as before (one major). */
  std::optional<RelayStrangers> strangers;
};

} // namespace pp::mesh
