#pragma once

#include "amp/L3/TrafficClass.h"
#include "mesh/l4/media_relay/MediaRelayErr.h"

#include "mesh/l4/media_relay/MediaRelayTypes.h"

#include "common/Error.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
namespace pp::mesh {

/**
 * Client surface of the `media_relay` L4 protocol (quote, attach, subscribe, send). Feature-
 * neutral: the session id and auth are opaque (a call id today; a broadcast session later).
 * Fakeable in unit tests. Wire field names are unchanged — relays parse the JSON field
 * `call_id`.
 */
/** Why a client's media_relay session ended without its owner's own Detach (observers). */
enum class MediaRelayClientLoss : uint8_t {
  /** The channel to the hop died. */
  TransportLost,
  /** Another attach took the (single) client session. */
  Replaced,
  /** Someone detached the client session. */
  Detached,
};

/** The client's view of its relay session, in the relay's own terms (the app maps it for its chrome). */
struct MediaRelayClientHealth {
  bool attached = false;
  /** The best-effort data lane to the hop (kMediaRelayDataProtocolId) is open: media goes and comes only there. */
  bool data_lane = false;
  /** Media frames dropped while the hop's data lane was opening or reopening (never sent on the control channel). */
  uint64_t lane_wait_drops = 0;
  /** The association to the relay; none when attached to this device's own hop. */
  bool link_available = false;
  /**
   * Which link these are (unique per link instance): a delta between two samples means something
   * only for the same link — a move can land on a long-lived link whose counters are far along.
   */
  uint64_t link_id = 0;
  /** Cumulative Reliable figures of that association (Amp `ConnectionStats`). */
  uint64_t reliable_sent = 0;
  uint64_t retransmits = 0;
  /** Smoothed round trip; -1 before the first sample. */
  int64_t srtt_ms = -1;
};

class IMediaRelayClient {
public:
  virtual ~IMediaRelayClient() = default;

  virtual Roe<std::string> LocalPeerIdBase58() const = 0;
  virtual bool IsStarted() const = 0;
  virtual MediaRelayRoe<MediaRelayQuote> RequestQuote(const std::string& hop_peer_key,
                                                      const MediaRelayQuoteRequest& request, int timeout_ms = 8000) = 0;
  /** Prefer over sync RequestQuote when MeshPump + PostToIo are available. */
  virtual void RequestQuoteAsync(const std::string& hop_peer_key, const MediaRelayQuoteRequest& request,
                                 std::function<void(MediaRelayRoe<MediaRelayQuote>)> on_done, int timeout_ms = 8000) {
    if (on_done) {
      on_done(RequestQuote(hop_peer_key, request, timeout_ms));
    }
  }
  virtual MediaRelayRoe<MediaRelayAttachResult> AcceptAndAttach(
      const std::string& hop_peer_key, const std::string& quote_id, const std::string& session_id,
      const std::string& auth_stub, std::function<void(MediaDataFrame)> on_frame, int timeout_ms = 8000) = 0;
  virtual void AcceptAndAttachAsync(const std::string& hop_peer_key, const std::string& quote_id,
                                    const std::string& session_id, const std::string& auth_stub,
                                    std::function<void(MediaDataFrame)> on_frame,
                                    std::function<void(MediaRelayRoe<MediaRelayAttachResult>)> on_done,
                                    int timeout_ms = 8000) {
    if (on_done) {
      on_done(AcceptAndAttach(hop_peer_key, quote_id, session_id, auth_stub, std::move(on_frame), timeout_ms));
    }
  }
  /**
   * A seat at the relay `quote` came from (docs/contracts/MEDIA_RELAY_SEATS.md; MediaRelayClientCoordinator::
   * StartSeatAttach). Default: not served (NotAttached).
   */
  virtual void AttachSeatAsync(const std::string& /*hop_peer_key*/, const MediaRelayQuote& /*quote*/,
                               MediaRelaySeatFn /*seat*/, std::optional<std::string> /*v1_session_id*/,
                               std::function<void(MediaDataFrame)> /*on_frame*/,
                               std::function<void(MediaRelayRoe<MediaRelayAttachResult>)> on_done,
                               int /*timeout_ms*/ = 8000) {
    if (on_done) {
      on_done(MediaRelayFailure::Of(MediaRelayErr::NotAttached, "seats not served"));
    }
  }
  /** A seat at this node's own relay (MediaRelayClientCoordinator::AttachAsLocalSeat). Default: not served. */
  virtual MediaRelayRoe<MediaRelayAttachResult> AttachAsLocalSeat(MediaRelaySeatFn /*seat*/,
                                                                  std::function<void(MediaDataFrame)> /*on_frame*/) {
    return MediaRelayFailure::Of(MediaRelayErr::NotAttached, "seats not served");
  }
  /** Move a seat to its next key (MediaRelayClientCoordinator::Rekey). Default: NotAttached. */
  virtual void Rekey(MediaRelaySeatHandle /*seat*/, std::function<void(MediaRelayRekey)> done) {
    if (done) {
      done(MediaRelayRekey::NotAttached);
    }
  }
  /** After AcceptAndAttach and the call's media start — begin inbound frame delivery. */
  virtual void StartClientFrameReader() = 0;
  /**
   * Client session-end observers (each feature that attaches registers its own): transport loss,
   * replacement by another attach, and Detach. Every observer hears every end; each decides whether
   * the session was its own (e.g. remove the observer before your own Detach, or react to
   * TransportLost only). Returns a token for Remove (0 = unsupported). Delivered on the mesh io
   * thread, never under the client's lock; a notice already queued may still arrive after Remove.
   */
  virtual uint64_t AddClientTransportLostObserver(std::function<void(MediaRelayClientLoss)> /*observer*/) { return 0; }
  virtual void RemoveClientTransportLostObserver(uint64_t /*token*/) {}
  /** In-call hop: join local HostSession without dialing self. */
  virtual MediaRelayRoe<MediaRelayAttachResult> AttachAsLocalHop(const std::string& session_id,
                                                                 std::function<void(MediaDataFrame)> on_frame) = 0;
  virtual MediaRelayRoe<void> Subscribe(uint32_t stream_id, uint16_t channel_id) = 0;
  /**
   * Stop taking `stream_id` on `channel_id`: the relay forwards it no more, and a frame of it already on its way is
   * dropped here. Not subscribed (or not attached): nothing to do.
   */
  virtual MediaRelayRoe<void> Unsubscribe(uint32_t stream_id, uint16_t channel_id) = 0;
  virtual MediaRelayRoe<void> SendFrame(const MediaDataFrame& frame) = 0;
  /** Ask the hop for a publisher's data frames again (MediaRelayClientCoordinator::RequestRepair); default: refused. */
  virtual MediaRelayRoe<void> RequestRepair(uint32_t /*stream_id*/, uint16_t /*channel_id*/,
                                            std::vector<uint32_t> /*seqs*/) {
    return MediaRelayFailure::Of(MediaRelayErr::NotAttached, "repairs not served");
  }
  /** Told the seqs of this publisher's data channel the hop asks for again; default: never told. */
  virtual void SetRepairHandler(std::function<void(uint16_t channel_id, std::vector<uint32_t> seqs)> /*on_repair*/) {}
  /**
   * Told who else publishes in the session (MediaRelayPublishers.h): a stream joined or left, by its id. Only when the
   * quote offered `publishers` and the relay answered it (MediaRelayQuote::publishers); otherwise nothing comes, and a
   * caller must not wait for it. On attach the full set arrives as joins (and leaves of what is gone); a session's end
   * forgets the set without telling it. On the mesh io lane: the handler must not block. Default: never told.
   */
  virtual void SetPublisherHandler(std::function<void(uint32_t stream_id, bool joined)> /*on_publisher*/) {}
  virtual void Detach() = 0;
  virtual bool IsAttached() const = 0;
  virtual bool IsLocalHopAttached() const = 0;
  /** Hop drop pressure 0..1; the relay does not report one yet, so 0. */
  virtual double PathPressure() const { return 0.0; }
  /** What this client may send to its hop now (MediaRelayClientCoordinator::SendBudget); default: none known. */
  virtual std::optional<pp::amp::LinkSendBudget> SendBudget() const { return std::nullopt; }
  /** The session's health; default empty. */
  virtual MediaRelayClientHealth HealthSnapshot() const { return {}; }
};

} // namespace pp::mesh
