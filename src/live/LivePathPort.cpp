#include "mesh/live/LivePathPort.h"

#include <algorithm>

#include "mesh/l4/shared/ProductChannelPolicies.h"

#include <utility>
#include <vector>

namespace pp::mesh {

pp::amp::PortPolicies LivePathPolicies() {
  return {pp::amp::CallMediaControlChannelPolicy(), pp::amp::CallMediaChannelPolicy()};
}

namespace {

PeerLinkKind KindOf(const std::vector<pp::amp::LinkSnapshotEx>& links, const pp::amp::LinkHandle link) {
  for (const auto& snap : links) {
    if (snap.handle == link) {
      if (snap.transport == pp::amp::TransportClass::Carrier) {
        return PeerLinkKind::Relayed;
      }
      return snap.path_kind == pp::amp::LinkPathKind::Punched ? PeerLinkKind::Punched : PeerLinkKind::Direct;
    }
  }
  return PeerLinkKind::Unknown;
}

} // namespace

PeerLinkKind LivePathLinkKind(const pp::amp::AmpGuest& guest, const std::string& peer_id,
                              const pp::amp::LinkHandle link) {
  return KindOf(guest.LinksOfPeer(peer_id), link);
}

PeerLinkKind LivePathLinkKind(const pp::amp::AmpRuntime& runtime, const std::string& peer_id,
                              const pp::amp::LinkHandle link) {
  return KindOf(runtime.LinksOfPeer(peer_id), link);
}

namespace {

class MeshPortAdapter final : public LivePathPort {
public:
  explicit MeshPortAdapter(std::shared_ptr<MeshPort> port) : port_(std::move(port)) {}

  bool Serve(pp::amp::ProtocolPort::Inbound on_inbound) override { return port_->Serve(std::move(on_inbound)); }
  void StopServing() override { port_->StopServing(); }
  void Open(const pp::amp::LinkHandle link, const pp::amp::ChannelClass cls, const std::chrono::milliseconds within,
            pp::amp::PortHandlers handlers, MeshPortOpenCb done) override {
    port_->Open(link, cls, within, std::move(handlers), std::move(done));
  }
  void Open(const std::string& peer_id, const PeerReachRequest& request, const pp::amp::ChannelClass cls,
            const std::chrono::milliseconds within, pp::amp::PortHandlers handlers, MeshPortOpenCb done) override {
    port_->Open(peer_id, request, cls, within, std::move(handlers), std::move(done));
  }

private:
  std::shared_ptr<MeshPort> port_;
};

class AmpPortAdapter final : public LivePathPort, public std::enable_shared_from_this<AmpPortAdapter> {
public:
  AmpPortAdapter(const pp::amp::AmpGuest& guest, std::shared_ptr<pp::amp::ProtocolPort> port)
      : guest_(guest), port_(std::move(port)) {}

  bool Serve(pp::amp::ProtocolPort::Inbound on_inbound) override { return port_->Serve(std::move(on_inbound)); }
  void StopServing() override { port_->StopServing(); }

  void Open(const pp::amp::LinkHandle link, const pp::amp::ChannelClass cls, const std::chrono::milliseconds within,
            pp::amp::PortHandlers handlers, MeshPortOpenCb done) override {
    port_->Open(link, cls, within, std::move(handlers), WithKind(std::move(done)));
  }

  void Open(const std::string& peer_id, const PeerReachRequest& request, const pp::amp::ChannelClass cls,
            const std::chrono::milliseconds within, pp::amp::PortHandlers handlers, MeshPortOpenCb done) override {
    if (request.exclude_direct) {
      // Relay-only: the peer's relayed link, never a direct one (read on the lane, where the open runs).
      guest_.PostToIo([self = shared_from_this(), peer_id, cls, within, handlers = std::move(handlers),
                       done = std::move(done)]() mutable {
        for (const auto& snap : self->guest_.LinksOfPeer(peer_id)) {
          if (snap.transport == pp::amp::TransportClass::Carrier) {
            self->port_->Open(snap.handle, cls, within, std::move(handlers), self->WithKind(std::move(done)));
            return;
          }
        }
        if (done) {
          done(pp::amp::PortOpenFailure::Of(pp::amp::PortOpenErr::Unreachable,
                                            "live paths: no relayed link to the peer (exclude_direct)"));
        }
      });
      return;
    }
    port_->Open(peer_id, cls, within, std::move(handlers), WithKind(std::move(done)));
  }

private:
  /** Amp's answer with the link's kind, read on the lane as the answer arrives. */
  pp::amp::PortOpenCb WithKind(MeshPortOpenCb done) {
    return [guest = guest_, done = std::move(done)](pp::amp::PortOpenRoe opened) {
      if (!done) {
        return;
      }
      if (!opened) {
        done(std::move(opened.error()));
        return;
      }
      MeshPortChannel channel{std::move(opened.value()), PeerLinkKind::Unknown};
      channel.kind = LivePathLinkKind(guest, channel.channel.peer_id, channel.channel.link);
      done(std::move(channel));
    };
  }

  pp::amp::AmpGuest guest_;
  std::shared_ptr<pp::amp::ProtocolPort> port_;
};

} // namespace

std::shared_ptr<LivePathPort> MeshLivePathPort(std::shared_ptr<MeshPort> port) {
  return port ? std::make_shared<MeshPortAdapter>(std::move(port)) : nullptr;
}

bool IsLivePathProtocol(const LivePathProtocol& protocol) {
  const auto has = [&](const pp::amp::ChannelClass cls) {
    return std::any_of(protocol.policies.begin(), protocol.policies.end(),
                       [cls](const pp::amp::ChannelPolicy& policy) { return policy.cls == cls; });
  };
  return !protocol.protocol_id.empty() && has(pp::amp::ChannelClass::RealtimeControl) &&
         has(pp::amp::ChannelClass::Realtime);
}

std::shared_ptr<LivePathPort> AmpLivePathPort(const pp::amp::AmpGuest& guest, const LivePathProtocol& protocol) {
  if (!IsLivePathProtocol(protocol)) {
    return nullptr;
  }
  auto port = guest.Port(protocol.protocol_id, protocol.policies);
  return port ? std::make_shared<AmpPortAdapter>(guest, std::move(port)) : nullptr;
}

std::shared_ptr<LivePathPort> AmpLivePathPort(pp::amp::AmpRuntime& runtime, const LivePathProtocol& protocol) {
  return AmpLivePathPort(runtime.Guest(), protocol);
}

} // namespace pp::mesh
