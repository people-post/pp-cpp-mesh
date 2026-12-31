#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/MeshHost.h"
#include "mesh/host/MeshHostInternal.h"
#include "mesh/host/UdpSocketProbe.h"
#include "mesh/testing/mesh_harness_support.h"
#include "mesh/l4/media_relay/serve/MediaRelayServer.h"

#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "common/metrics/MetricsRegistry.h"
#include "crypto/PeerId.h"
#include "crypto/MlDsa.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>

namespace pp::mesh {
namespace {

using namespace std::chrono_literals;

/** A MeshHost on a loopback UDP socket, serving nothing, its connectivity wired. */
struct Node {
  MetricsRegistry metrics;
  MeshHost host{MeshExecutors{}, metrics};
  MeshConnectivity connectivity;

  bool Start() {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    if (!keys) {
      return false;
    }
    MeshHostConfig config;
    config.mesh_enabled = true;
    config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
    config.host.device_ml_dsa_public_key = std::move(keys->public_key);
    if (!host.Start(config)) {
      return false;
    }
    MeshConnectivityDeps deps;
    deps.mesh = [this]() { return &host; };
    connectivity.SetDeps(std::move(deps));
    connectivity.Wire();
    return true;
  }

  /** The order a product stops in (docs/THREADING.md § Shutdown order). */
  void Stop() {
    connectivity.InvalidateAsyncOps();
    host.AbortInflightCircuitRequests();
    host.Stop();
    connectivity.ResetAfterMeshStop();
    connectivity.Clear();
  }

  ~Node() { Stop(); }

  /**
   * Whether the local view comes to meet `holds` within `within`. Well under the periodic refresh (5 s), and asked
   * right after a Wire (which arms that refresh again): a view that met it was republished by the change itself.
   */
  bool ViewMeets(const std::function<bool(const MeshLocalView&)>& holds, std::chrono::milliseconds within) const {
    const auto deadline = std::chrono::steady_clock::now() + within;
    while (true) {
      if (holds(*connectivity.LocalView())) {
        return true;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(10ms);
    }
  }
};

constexpr auto kWithin = 2000ms;

TEST(MeshLocalViewTest, MediaRelayServingFollowsServeInboundAtOnce) {
  ASSERT_GE(sodium_init(), 0);
  Node node;
  ASSERT_TRUE(node.Start());
  {
    const auto view = node.connectivity.LocalView();
    ASSERT_TRUE(view->amp_up);
    EXPECT_TRUE(view->media_relay_started) << "built and started on every host whose Amp is up";
    EXPECT_FALSE(view->media_relay_serving) << "it serves no media relay: started, but taking no new work";
  }

  node.connectivity.Wire(); // the periodic refresh starts over: the change below is 5 s from it
  ASSERT_TRUE(node.host.SetMediaRelayServeInbound(true));
  EXPECT_TRUE(node.ViewMeets([](const MeshLocalView& view) { return view.media_relay_serving; }, kWithin))
      << "serving on: shown without waiting for the periodic refresh";
  EXPECT_TRUE(node.connectivity.LocalView()->media_relay_started);

  node.connectivity.Wire();
  ASSERT_TRUE(node.host.SetMediaRelayServeInbound(false));
  EXPECT_TRUE(node.ViewMeets([](const MeshLocalView& view) { return !view.media_relay_serving; }, kWithin))
      << "serving off: shown without waiting for the periodic refresh";
  EXPECT_TRUE(node.connectivity.LocalView()->media_relay_started) << "turned off, the server stays started";
}

TEST(MeshLocalViewTest, MediaRelayServingNeedsTheServerStarted) {
  ASSERT_GE(sodium_init(), 0);
  Node node;
  ASSERT_TRUE(node.Start());
  MediaRelayServer* server = MeshHostInternal::AmpMediaRelayServer(node.host);
  ASSERT_NE(server, nullptr);
  node.connectivity.Wire();
  ASSERT_TRUE(node.connectivity.LocalView()->media_relay_started);
  server->Stop(); // the view is not told of a stop: the change below republishes it
  ASSERT_TRUE(node.host.SetMediaRelayServeInbound(true));
  // That view holds the stop and ServeInbound on: serving needs the server started too.
  EXPECT_TRUE(node.ViewMeets([](const MeshLocalView& view) { return !view.media_relay_started; }, kWithin));
  const auto view = node.connectivity.LocalView();
  EXPECT_FALSE(view->media_relay_started);
  EXPECT_FALSE(view->media_relay_serving) << "stopped: it takes no work, whatever ServeInbound says";
}

/** In-memory IO whose socket is dead until a reopen, which binds it on another port. */
class MovingDatagramIo final : public pp::adp::DatagramIo {
public:
  MovingDatagramIo(std::shared_ptr<pp::adp::DatagramIo> io, std::shared_ptr<pp::adp::DatagramIo> moved_to)
      : io_(std::move(io)), moved_to_(std::move(moved_to)) {}
  Roe<void> SendTo(const pp::adp::IpEndpoint& peer, std::span<const uint8_t> datagram) override {
    return io_->SendTo(peer, datagram);
  }
  Roe<std::optional<std::pair<pp::adp::IpEndpoint, std::vector<uint8_t>>>> RecvFrom() override {
    if (moved_to_) {
      return Error("recvfrom errno=57"); // dead until the reopen
    }
    return io_->RecvFrom();
  }
  pp::adp::IpEndpoint LocalEndpoint() const override { return io_->LocalEndpoint(); }
  Roe<void> Reopen() override {
    if (moved_to_) {
      io_ = std::move(moved_to_);
    }
    return {};
  }

private:
  std::shared_ptr<pp::adp::DatagramIo> io_;
  std::shared_ptr<pp::adp::DatagramIo> moved_to_;
};

// The socket came back on another port: the view a consumer on another owner reads names it when the check is told —
// before the periodic refresh.
TEST(MeshLocalViewTest, TheViewNamesTheSocketsNewPortWhenThePortChangeIsTold) {
  ASSERT_GE(sodium_init(), 0);
  auto clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  auto hub = pp::adp::MemoryDatagramIo::MakeHub();
  const pp::adp::IpEndpoint moved_to = pp::adp::IpEndpoint::V4(10, 0, 0, 9, 1001);
  auto io = std::make_shared<MovingDatagramIo>(
      std::make_shared<pp::adp::MemoryDatagramIo>(hub, pp::adp::IpEndpoint::V4(10, 0, 0, 9, 1000)),
      std::make_shared<pp::adp::MemoryDatagramIo>(hub, moved_to));
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(static_cast<bool>(keys));
  pp::amp::AmpStack::Config cfg;
  cfg.identity.ml_dsa_secret_key = std::move(keys->secret_key);
  cfg.identity.ml_dsa_public_key = std::move(keys->public_key);
  auto peer_id = crypto::PeerIdFromMlDsaPublicKey(cfg.identity.ml_dsa_public_key);
  ASSERT_TRUE(static_cast<bool>(peer_id));
  cfg.local_peer_id = *peer_id;
  cfg.link_config = test::AmpMeshTestLinkConfig();
  auto stack = pp::amp::AmpStack::Create(io, clock, cfg);
  ASSERT_TRUE(static_cast<bool>(stack));
  auto listen = pp::amp::FormatAdpMultiaddr(io->LocalEndpoint(), *peer_id);
  ASSERT_TRUE(static_cast<bool>(listen));
  const auto expected = pp::amp::FormatAdpMultiaddr(moved_to, *peer_id);
  ASSERT_TRUE(static_cast<bool>(expected));

  MetricsRegistry metrics;
  MeshHost host{MeshExecutors{}, metrics};
  ASSERT_TRUE(static_cast<bool>(MeshHostInternal::AttachAmpStack(host, std::move(*stack), *listen)));
  MeshConnectivity connectivity;
  MeshConnectivityDeps deps;
  deps.mesh = [&host]() { return &host; };
  connectivity.SetDeps(std::move(deps));
  connectivity.Wire();
  ASSERT_EQ(connectivity.LocalView()->amp_listen_multiaddr, *listen);

  std::optional<UdpSocketCheck> check;
  std::shared_ptr<const MeshLocalView> view_when_told;
  host.SetOnUdpSocketCheck([&](const UdpSocketCheck& c) {
    check = c;
    view_when_told = connectivity.LocalView();
  });
  host.EnsureUdpSocketAlive(UdpSocketCheckReason::Requested);
  for (int i = 0; i < 100 && !check; ++i) {
    host.Tick();
    clock->Advance(50);
  }
  host.SetOnUdpSocketCheck({});
  ASSERT_TRUE(check.has_value());
  EXPECT_TRUE(check->port_changed);
  ASSERT_NE(view_when_told, nullptr);
  EXPECT_EQ(view_when_told->amp_listen_multiaddr, *expected);
  EXPECT_EQ(view_when_told->advertised_listen_multiaddrs, host.AdvertisedListenMultiaddrs());
  for (const std::string& ma : view_when_told->punch_candidate_addrs) {
    EXPECT_EQ(ma.find("/udp/1000/"), std::string::npos) << ma;
  }

  // The order a product stops in (docs/THREADING.md § Shutdown order).
  connectivity.InvalidateAsyncOps();
  host.Stop();
  connectivity.ResetAfterMeshStop();
  connectivity.Clear();
}

} // namespace
} // namespace pp::mesh
