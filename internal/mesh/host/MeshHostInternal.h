#pragma once

// Internal to the mesh (v12; not installed): its own code's reach into a MeshHost — the objects the host composes, the
// chat port, and attaching a stack a test or probe built. A consumer uses the host methods, MeshConnectivity's
// MeshPort and the guest view (MeshHost::AmpGuest); tests and probes attach a stack through mesh/testing/host_testing.h.

#include "amp/link/AmpStack.h"
#include "common/Error.h"
#include "mesh/host/ChatPeerLinks.h"
#include "mesh/host/MeshHost.h"
#include "mesh/l4/media_relay/serve/MediaRelayServer.h"
#include "mesh/types/AddressDisclosure.h"
#include "common/metrics/MetricsRegistry.h"

#include <memory>
#include <optional>
#include <string>

namespace pp::mesh {

class MeshHostInternal {
public:
  static pp::amp::AmpStack* Amp(MeshHost& host) { return host.Amp(); }
  static const pp::amp::AmpStack* Amp(const MeshHost& host) { return host.Amp(); }
  static ReachabilityEngine& Reachability(MeshHost& host) { return host.Reachability(); }
  /** A serving host: it climbs again periodically (start_reachability_probe), and parks when nothing above holds. */
  static bool ClimbsReach(const MeshHost& host) { return host.periodic_climb_; }
  static std::optional<MeshChatDeps> ChatDeps(MeshHost& host) { return host.ChatDeps(); }
  static std::optional<MeshCircuitDeps> CircuitDeps(MeshHost& host) { return host.CircuitDeps(); }
  static CircuitRelayServer* AmpCircuitServer(MeshHost& host) { return host.AmpCircuitServer(); }
  static CircuitClientCoordinator* AmpCircuitClient(MeshHost& host) { return host.AmpCircuitClient(); }
  static MediaRelayServer* AmpMediaRelayServer(MeshHost& host) { return host.AmpMediaRelayServer(); }
  static MediaRelayClientCoordinator* AmpMediaRelayClientCoord(MeshHost& host) {
    return host.AmpMediaRelayClientCoord();
  }
  static AmpCircuitHopRegistry* AmpCircuitHops(MeshHost& host) { return host.AmpCircuitHops(); }
  static DialBackClient* AmpDialBack(MeshHost& host) { return host.AmpDialBack(); }
  static AmpPunchCoordinator* AmpPunch(MeshHost& host) { return host.AmpPunch(); }
  /**
   * Run on the io lane after the host's addresses moved to the socket's new port (UdpSocketCheck::port_changed), before
   * the check's observer is told: what is published from them is rebuilt first. Set on the io lane; empty: none.
   */
  static void SetOnAddressesMoved(MeshHost& host, std::function<void()> on_moved) {
    host.on_addresses_moved_ = std::move(on_moved);
  }
  /**
   * Whether this host may dial, punch toward or look up `peer_id` itself (the gate SetAddressDisclosure gave, read
   * now; none given: yes). Third parties the mesh dials for its own needs are not asked about.
   */
  static bool AllowsDirect(const MeshHost& host, const std::string& peer_id) {
    return pp::mesh::AllowsDirect(host.address_disclosure_.load(std::memory_order_acquire), peer_id);
  }
  static AmpDhtProtocol* AmpDht(MeshHost& host) { return host.AmpDht(); }
  static AmpDirectoryProtocol* AmpDirectory(MeshHost& host) { return host.AmpDirectory(); }

  /**
   * The media relay server a host makes (in EnsureAmpL4Coordinators, before its hosting starts it): it takes no work
   * until its host says so (the services a Start or AttachAmpStack applies, SetMediaRelayServeInbound).
   */
  static std::unique_ptr<MediaRelayServer> NewMediaRelayServer(pp::amp::AmpRuntime& runtime, MetricsRegistry& metrics) {
    auto server = std::make_unique<MediaRelayServer>(runtime, metrics);
    server->SetServeInbound(false); // its host says whether it takes work, as the circuit server
    return server;
  }

  /** Run `host` on a stack the caller built; `own_driver`: its own driver thread and executors (a product's Start). */
  static Roe<void> AttachAmpStack(MeshHost& host, std::unique_ptr<pp::amp::AmpStack> stack,
                                  std::string listen_multiaddr = {}, const bool own_driver = false) {
    return host.AttachAmpStack(std::move(stack), std::move(listen_multiaddr),
                               own_driver ? MeshHost::AttachDrive::MeshPump : MeshHost::AttachDrive::Manual);
  }
};

} // namespace pp::mesh
