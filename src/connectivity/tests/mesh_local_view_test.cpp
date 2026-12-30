#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/MeshHost.h"
#include "mesh/host/MeshHostInternal.h"
#include "mesh/l4/media_relay/serve/MediaRelayServer.h"

#include "common/metrics/MetricsRegistry.h"
#include "crypto/MlDsa.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <functional>
#include <memory>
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

} // namespace
} // namespace pp::mesh
