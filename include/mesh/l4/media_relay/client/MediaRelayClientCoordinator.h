#pragma once

#include "amp/link/AmpRuntime.h"
#include "mesh/l4/media_relay/MediaRelayBundleLogic.h"
#include "mesh/l4/media_relay/MediaRelayErr.h"
#include "mesh/l4/media_relay/MediaRelayTypes.h"
#include "mesh/l4/media_relay/client/IMediaRelayClient.h"
#include "mesh/l4/media_relay/serve/MediaRelayServer.h"
#include "mesh/types/ServiceLoad.h"

#include "common/Error.h"
#include <chrono>
#include <functional>
#include <memory>
#include <string>

namespace pp::mesh {

/**
 * Client side of `/pp-mesh/datagram-relay/1.0.0` on AmpRuntime: outbound quote and accept → attach bundles to a hop,
 * then the one attached client session (subscribe / send / frames / loss observers). Both its channels — control
 * (reliable) and the data lane (best effort, all media) — ride the hop's link: direct, or nested through a circuit
 * relay when the hop is reachable only that way (reached before the quote, ICircuitHopReach). MeshHost owns one when
 * Amp is up; `AmpMediaRelayClient` adapts it to `IMediaRelayClient`
 *.
 *
 * `local_server` (optional, must outlive this) is this node's `MediaRelayServer`: when the hop is
 * this node, `AttachAsLocalHop` joins the hosted session without dialing itself.
 */
class MediaRelayClientCoordinator {
public:
  using Err = MediaRelayErr;
  using Failure = MediaRelayFailure;
  using QuoteFinished = std::function<void(MediaRelayRoe<MediaRelayQuote>)>;
  using AttachFinished = std::function<void(MediaRelayRoe<MediaRelayAttachResult>)>;

  /** Reaching the hop failed (its OpenChannel): our code, the link's chain in `message`. */
  static Failure WrapLinkFailure(const pp::amp::LinkFailure& link);
  using FrameHandler = std::function<void(MediaDataFrame)>;

  explicit MediaRelayClientCoordinator(pp::amp::AmpRuntime& runtime, MediaRelayServer* local_server = nullptr);
  ~MediaRelayClientCoordinator();

  MediaRelayClientCoordinator(const MediaRelayClientCoordinator&) = delete;
  MediaRelayClientCoordinator& operator=(const MediaRelayClientCoordinator&) = delete;

  void Start();
  void Stop();
  bool IsStarted() const;

  /** Where the hops' own group-call levels go as their replies say them
   * (MeshHost's PeerLoadBook). */
  void SetPeerLoadBook(PeerLoadBook* book);

  /**
   * A StartQuote, StartAttach or StartSeatAttach refused at once (the service is not started, the hop has neither an
   * endpoint nor a link, or an attach lacks an id, a name or a seat function it needs) returns an empty id and still
   * answers `on_finished` once, posted to the io lane, with the failure (MediaRelayErr::NotStarted, HopNoEndpoint or
   * BadRequest).
   */
  MediaRelaySessionId StartQuote(const std::string& hop_peer_key, const MediaRelayQuoteRequest& request,
                                 QuoteFinished on_finished, int timeout_ms = 8000);

  MediaRelaySessionId StartAttach(const std::string& hop_peer_key, const std::string& quote_id,
                                  const std::string& call_id, const std::string& auth_stub, FrameHandler on_frame,
                                  AttachFinished on_finished, int timeout_ms = 8000);

  /**
   * Take a seat at the relay `quote` came from (docs/contracts/MEDIA_RELAY_SEATS.md): a keyed quote (seat_version 2)
   * attaches by its name, with the key `seat` gives for that relay; a quote that fell back to v1 attaches as an older
   * seat under `v1_session_id`. The result names the seat (MediaRelayAttachResult::seat) for Rekey. `seat` is never
   * called after the attach failed or was cancelled, nor after its seat went or Detach returned.
   */
  MediaRelaySessionId StartSeatAttach(const std::string& hop_peer_key, const MediaRelayQuote& quote,
                                      MediaRelaySeatFn seat, std::optional<std::string> v1_session_id,
                                      FrameHandler on_frame, AttachFinished on_finished, int timeout_ms = 8000);
  /**
   * Move `seat` to the key its function gives now (MEDIA_RELAY_SEATS.md § Rekey). Any thread; never inline: the
   * function is called on the io lane (under the io lock), and `done` once, on the io lane, within about
   * kMediaRelayRekeyWait (at Stop, on the stopping thread). Rekeys are run and sent in call order; the mesh never sends a
   * `key` again. A `key` the relay answers late keeps its place: the answers after it still meet their own keys.
   */
  void Rekey(MediaRelaySeatHandle seat, std::function<void(MediaRelayRekey)> done);
  /** Test: how long a `key` waits for the relay's answer (default kMediaRelayRekeyWait). */
  void SetRekeyWaitForTest(std::chrono::milliseconds wait);

  void Cancel(MediaRelaySessionId id);
  /**
   * Cancel(id) for later, on any thread: bound to this coordinator's life, so a no-op once it stopped or went away (a
   * timer of the host's may outlive it).
   */
  std::function<void()> CancelLater(MediaRelaySessionId id);
  void AbortInflight();

  MediaRelayBundlePhase Phase(MediaRelaySessionId id) const;
  bool IsSessionActive(MediaRelaySessionId id) const;

  void StartClientFrameReader();
  uint64_t AddClientTransportLostObserver(std::function<void(MediaRelayClientLoss)> observer);
  void RemoveClientTransportLostObserver(uint64_t token);
  MediaRelayRoe<MediaRelayAttachResult> AttachAsLocalHop(const std::string& call_id,
                                                         std::function<void(MediaDataFrame)> on_frame);
  /**
   * The keyed form of AttachAsLocalHop: a seat at this node's own relay, by the name and key `seat` gives for it,
   * answered at once. `seat` is called inline, on this thread, under no mesh lock; it must not call back into this
   * client. A Detach or Stop while it is asked leaves no seat (Aborted). Never refused for room.
   */
  MediaRelayRoe<MediaRelayAttachResult> AttachAsLocalSeat(MediaRelaySeatFn seat, FrameHandler on_frame);
  MediaRelayRoe<void> Subscribe(uint32_t stream_id, uint16_t channel_id);
  MediaRelayRoe<void> Unsubscribe(uint32_t stream_id, uint16_t channel_id);
  MediaRelayRoe<void> SendFrame(const MediaDataFrame& frame);
  /**
   * The data track (pp-specs traffic-classes TC009): ask the hop for `stream_id`'s frames on data channel `channel_id`
   * again; it answers from its window and asks the publisher for the rest. At most kMediaRelayMaxRepairSeqs go.
   */
  MediaRelayRoe<void> RequestRepair(uint32_t stream_id, uint16_t channel_id, std::vector<uint32_t> seqs);
  /** Told when the hop asks this client (a publisher) for its data frames again: the channel and the seqs. */
  void SetRepairHandler(std::function<void(uint16_t channel_id, std::vector<uint32_t> seqs)> on_repair);
  /** IMediaRelayClient::SetPublisherHandler. */
  void SetPublisherHandler(std::function<void(uint32_t stream_id, bool joined)> on_publisher);
  /** Leave the seat. Once it returns, no seat function is called again, and none still runs (it waits for one). */
  void Detach();
  bool IsAttached() const;
  bool IsLocalHopAttached() const;
  double PathPressure() const;
  MediaRelayClientHealth HealthSnapshot() const;
  /**
   * What this client may send to its hop now (Amp's SendBudget on the link to it; pp-specs traffic-classes TC006): a
   * call's or a show's adaptation takes its budget from it. Any thread. nullopt: not attached to a remote hop.
   */
  std::optional<pp::amp::LinkSendBudget> SendBudget() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  pp::amp::AmpRuntime& runtime_;
};

} // namespace pp::mesh
