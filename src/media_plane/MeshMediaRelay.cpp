#include "mesh/media_plane/MeshMediaRelay.h"
#include "mesh/host/MeshHostInternal.h"

#include "mesh/l4/media_relay/client/AmpMediaRelayClient.h"

#include <utility>
namespace pp::mesh {
MeshMediaRelay::MeshMediaRelay(MeshConnectivity& connectivity) : connectivity_(connectivity) {
  redirectLogger("MeshMediaRelay");
}

MeshMediaRelay::~MeshMediaRelay() {
  Clear();
}

void MeshMediaRelay::Wire() {
  connectivity_.RunEdge([&]() {
    connectivity_.InvalidateObjects(); // rewire replaces the client earlier ports point at
    MeshHost* m = connectivity_.Mesh();
    if (!m || !AmpRelayAvailable()) {
      media_relay_client_.reset();
      log().warning << "media-relay transport unavailable (Amp required)";
      return;
    }
    MeshIoContext io;
    if (auto chat = MeshHostInternal::ChatDeps(*m)) {
      // Exclusive Amp Drive: io_pump is empty; MeshPump (or a harness Tick loop) progresses Amp.
      io = chat->io;
    }
    media_relay_client_ =
        std::make_unique<AmpMediaRelayClient>(*MeshHostInternal::AmpMediaRelayClientCoord(*m), io.io_pump,
                                              MeshHostInternal::Amp(*m)->LocalPeerId(), io.post_io, io.post_after);
    log().info << "media-relay transport=amp";
  });
}

void MeshMediaRelay::BindTestRelay(IMediaRelayClient* relay) {
  connectivity_.RunEdge([&]() { test_relay_ = relay; });
}

void MeshMediaRelay::ResetRelayClient() {
  connectivity_.RunEdge([&]() {
    connectivity_.InvalidateObjects();
    media_relay_client_.reset();
  });
}

void MeshMediaRelay::Clear() {
  connectivity_.RunEdge([&]() {
    connectivity_.InvalidateObjects();
    media_relay_client_.reset();
    test_relay_ = nullptr;
  });
}

bool MeshMediaRelay::AmpRelayAvailable() const {
  MeshHost* m = connectivity_.Mesh();
  return m && MeshHostInternal::Amp(*m) && MeshHostInternal::AmpMediaRelayClientCoord(*m) &&
         MeshHostInternal::AmpMediaRelayClientCoord(*m)->IsStarted();
}

MediaRelayAttachPorts MeshMediaRelay::RelayAttachPorts() const {
  MediaRelayAttachPorts ports;
  ports.relay = RelayClient();
  ports.dial = connectivity_.Dial();
  ports.service_reach = connectivity_.CircuitReach();
  ports.objects_alive = connectivity_.ObjectsToken();
  ports.objects_snap = connectivity_.ObjectsSnapshot();
  ports.work = connectivity_.WorkExecutor();
  return ports;
}

} // namespace pp::mesh
