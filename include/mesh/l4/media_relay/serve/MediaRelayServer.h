#pragma once

#include "mesh/l4/media_relay/MediaRelayErr.h"

#include "amp/link/AmpRuntime.h"
#include "common/metrics/MetricsRegistry.h"
#include "mesh/l4/media_relay/MediaRelayDataRepair.h"
#include "mesh/l4/media_relay/MediaRelayPublishers.h"
#include "mesh/l4/media_relay/MediaRelayTypes.h"
#include "mesh/l4/media_relay/MediaRelayVideoLevels.h"
#include "mesh/l4/shared/RelayRuntimeStats.h"
#include "mesh/types/ServiceLoad.h"

#include "common/Error.h"
#include <chrono>
#include <functional>
#include <memory>
#include <string>

namespace pp::mesh {

/**
 * Serving side of `/pp-mesh/datagram-relay/1.0.0` on AmpRuntime: answers inbound quote / accept / attach under the
 * admission policy, keeps the quote book, and fans frames out between the participants of each hosted session. MeshHost
 * owns one when Amp is up; the protocol handler is always registered and `SetServeInbound(false)` refuses new work.
 *
 * This node's own client can join a hosted session without dialing itself (the local hop):
 * `MediaRelayClientCoordinator` drives the `*Local` calls. Lock order: client → server.
 */
class MediaRelayServer {
public:
  using FrameHandler = std::function<void(MediaDataFrame)>;

  /** `metrics`: where it records (its MeshHost's registry). */
  explicit MediaRelayServer(pp::amp::AmpRuntime& runtime, MetricsRegistry& metrics = MetricsRegistry::Global());
  ~MediaRelayServer();

  MediaRelayServer(const MediaRelayServer&) = delete;
  MediaRelayServer& operator=(const MediaRelayServer&) = delete;

  void Start();
  void Stop();
  bool IsStarted() const;

  /** When false, the inbound protocol handler refuses new quotes / attaches. */
  void SetServeInbound(bool serve);
  bool ServeInbound() const;
  void SetAdmissionPolicy(MediaRelayAdmissionPolicy policy);
  /** What its quotes offer (MB005, v13.11): the host's terms; the defaults are the quote it gave before. Any thread. */
  void SetTerms(MediaRelayTerms terms);
  /** Terms per quote, or none for SetTerms' (MediaRelayQuoteHook: on the io lane, never blocking). Any thread. */
  void SetQuoteHook(MediaRelayQuoteHook hook);
  /**
   * Whether this node is unreachable from outside now (reachability OutboundOnly or Blocked), for a policy's
   * RelayStrangers::UnlessUnreachable; read at each admission. Unset: reachable. Any thread.
   */
  void SetUnreachable(std::function<bool()> unreachable);
  /** Hosted sessions with participants, and those participants (aggregates only). Any thread. */
  MediaRelayRuntimeStats RuntimeStats() const;
  /** Which video levels this relay carries per publisher (from the operator's config). */
  void SetVideoPolicy(MediaRelayVideoPolicy policy);
  /** Whether this relay carries data channels, and the window it answers their repairs from (the node's config). */
  void SetDataPolicy(MediaRelayDataPolicy policy);
  /** Group calls hosted at most: the hard limit, and the 1.0 of its pressure (0 keeps the default). */
  void SetMaxSessions(size_t max_sessions);
  /**
   * This node's service levels (its MeshHost's): the server sets the group-call
   * pressure it sees, says the level in its replies, and opens no new call
   * while the level refuses it — a call it already hosts still takes its
   * members. Null: no level said, the hard limits only.
   */
  void SetLoadMonitor(ServiceLoadMonitor* monitor);
  /** Test: how long a session outlives its last participant (default kEmptySessionGrace). */
  void SetEmptySessionGraceForTest(std::chrono::milliseconds grace);
  /** Test: reset the next `count` data lanes participants open (a hop that lost them: busy, or restarted). */
  void SetResetDataLanesForTest(int count);

  /** Drop every hosted session, pending quote and the local participant. */
  void AbortInflight();

  // --- local participant (this node's client on its own hop) --------------------------------
  /** Join (or create) the hosted session for `call_id`; re-attaching the same call swaps the handler. */
  MediaRelayRoe<MediaRelayAttachResult> AttachLocal(const std::string& call_id, const std::string& local_peer_id,
                                                    FrameHandler on_frame);
  /** True when the local participant is in `call_id` as `local_peer_id`. */
  bool LocalAttachedTo(const std::string& call_id, const std::string& local_peer_id) const;
  void DetachLocal();
  bool IsLocalAttached() const;
  /** False when there is no local participant. */
  bool SubscribeLocal(uint32_t stream_id, uint16_t channel_id);
  /** False when there is no local participant. */
  bool UnsubscribeLocal(uint32_t stream_id, uint16_t channel_id);
  /** Fan a frame out from the local participant; false when there is none. */
  bool SendLocal(const MediaDataFrame& frame);
  /** The local participant as a publisher: told the seqs of its data channel a subscriber asked for (TC009). */
  void SetLocalRepairHandler(std::function<void(uint16_t channel_id, std::vector<uint32_t> seqs)> on_repair);
  /**
   * The local participant as a subscriber: told who publishes in its session (MediaRelayPublishers.h), first the full
   * set, then the changes, on the io lane. Empty: told nothing. Cleared when the local participant detaches.
   */
  void SetLocalPublishersHandler(std::function<void(const MediaRelayPublishers&)> on_publishers);
  /** The local participant as a subscriber asks for a publisher's data frames again; false when there is none. */
  bool RepairLocal(uint32_t stream_id, uint16_t channel_id, std::vector<uint32_t> seqs);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  pp::amp::AmpRuntime& runtime_;
};

} // namespace pp::mesh
