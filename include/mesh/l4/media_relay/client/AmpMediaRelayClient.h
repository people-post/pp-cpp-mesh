#pragma once

#include "mesh/l4/media_relay/client/MediaRelayClientCoordinator.h"
#include "mesh/l4/media_relay/client/IMediaRelayClient.h"

#include <chrono>
#include <functional>
#include <string>

namespace pp::mesh {

/**
 * IMediaRelayClient over MediaRelayClientCoordinator. Prefer RequestQuoteAsync / AcceptAndAttachAsync when MeshPump +
 * PostToIo are available; sync wrappers park (do not Tick while MeshPump owns Drive).
 */
class AmpMediaRelayClient final : public IMediaRelayClient {
public:
  using IoPost = std::function<void(std::function<void()>)>;
  using IoAfter = std::function<void(std::chrono::milliseconds, std::function<void()>)>;

  AmpMediaRelayClient(MediaRelayClientCoordinator& coordinator, std::string local_peer_id, IoPost post_io = {},
                      IoAfter post_after = {});

  Roe<std::string> LocalPeerIdBase58() const override;
  bool IsStarted() const override;

  void RequestQuoteAsync(const std::string& hop_peer_key, const MediaRelayQuoteRequest& request,
                         std::function<void(MediaRelayRoe<MediaRelayQuote>)> on_done, int timeout_ms = 8000) override;
  MediaRelayRoe<MediaRelayQuote> RequestQuote(const std::string& hop_peer_key, const MediaRelayQuoteRequest& request,
                                              int timeout_ms = 8000) override;

  void AcceptAndAttachAsync(const std::string& hop_peer_key, const std::string& quote_id, const std::string& session_id,
                            const std::string& auth_stub, std::function<void(MediaDataFrame)> on_frame,
                            std::function<void(MediaRelayRoe<MediaRelayAttachResult>)> on_done,
                            int timeout_ms = 8000) override;
  MediaRelayRoe<MediaRelayAttachResult> AcceptAndAttach(const std::string& hop_peer_key, const std::string& quote_id,
                                                        const std::string& session_id, const std::string& auth_stub,
                                                        std::function<void(MediaDataFrame)> on_frame,
                                                        int timeout_ms = 8000) override;

  void AttachSeatAsync(const std::string& hop_peer_key, const MediaRelayQuote& quote, MediaRelaySeatFn seat,
                       std::optional<std::string> v1_session_id, std::function<void(MediaDataFrame)> on_frame,
                       std::function<void(MediaRelayRoe<MediaRelayAttachResult>)> on_done,
                       int timeout_ms = 8000) override;
  MediaRelayRoe<MediaRelayAttachResult> AttachAsLocalSeat(MediaRelaySeatFn seat,
                                                          std::function<void(MediaDataFrame)> on_frame) override;
  void Rekey(MediaRelaySeatHandle seat, std::function<void(MediaRelayRekey)> done) override;

  void StartClientFrameReader() override;
  uint64_t AddClientTransportLostObserver(std::function<void(MediaRelayClientLoss)> observer) override;
  void RemoveClientTransportLostObserver(uint64_t token) override;
  MediaRelayRoe<MediaRelayAttachResult> AttachAsLocalHop(const std::string& session_id,
                                                         std::function<void(MediaDataFrame)> on_frame) override;
  MediaRelayRoe<void> Subscribe(uint32_t stream_id, uint16_t channel_id) override;
  MediaRelayRoe<void> Unsubscribe(uint32_t stream_id, uint16_t channel_id) override;
  MediaRelayRoe<void> SendFrame(const MediaDataFrame& frame) override;
  MediaRelayRoe<void> RequestRepair(uint32_t stream_id, uint16_t channel_id, std::vector<uint32_t> seqs) override;
  void SetRepairHandler(std::function<void(uint16_t channel_id, std::vector<uint32_t> seqs)> on_repair) override;
  void SetPublisherHandler(std::function<void(uint32_t stream_id, bool joined)> on_publisher) override;
  void Detach() override;
  bool IsAttached() const override;
  bool IsLocalHopAttached() const override;
  double PathPressure() const override;
  std::optional<pp::amp::LinkSendBudget> SendBudget() const override;
  MediaRelayClientHealth HealthSnapshot() const override;

private:
  MediaRelayClientCoordinator& coordinator_;
  IoPost post_io_;
  IoAfter post_after_;
  std::string local_peer_id_;
};

} // namespace pp::mesh
