#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/connectivity/MeshPort.h"

#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AmpRuntime.h"
#include "common/metrics/MetricsRegistry.h"
#include "crypto/MlDsa.h"
#include "mesh/host/MeshHost.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace pp::mesh {
namespace {

using namespace std::chrono_literals;
using pp::amp::PortOpenErr;
using pp::amp::PortOpenRoe;

constexpr const char* kEcho = "/pp-mesh-test/port-echo/1";

/** A mesh node as a product wires one: a MeshHost on a real loopback UDP socket, its connectivity wired. */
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

  /** "/ip4/127.0.0.1/udp/<port>/adp/2/p2p/<PeerId>": where a peer on this machine reaches it. */
  std::string LoopbackMultiaddr() const {
    const std::string& listen = host.AmpListenMultiaddr();
    const auto udp = listen.find("/udp/");
    const auto port_end = listen.find('/', udp + 5);
    return "/ip4/127.0.0.1/udp/" + listen.substr(udp + 5, port_end - udp - 5) + "/adp/2/p2p/" + host.LocalPeerId();
  }

  /** The product's order (LabNode::Stop; THREADING.md § Shutdown order). */
  void Stop() {
    connectivity.InvalidateAsyncOps();
    host.AbortInflightCircuitRequests();
    host.Stop();
    connectivity.ResetAfterMeshStop();
    connectivity.Clear();
  }

  ~Node() { Stop(); }
};

/** What the frame handlers saw, shared with them (they run on the io lane). */
struct Tally {
  std::mutex mu;
  std::condition_variable cv;
  std::vector<std::string> frames;

  void Add(std::string frame) {
    std::lock_guard lock(mu);
    frames.push_back(std::move(frame));
    cv.notify_all();
  }
  size_t WaitFor(size_t n, std::chrono::milliseconds within) {
    std::unique_lock lock(mu);
    cv.wait_for(lock, within, [&] { return frames.size() >= n; });
    return frames.size();
  }
};

/** Open on `port` and wait for the answer (`within` + slack). */
std::optional<PortOpenRoe> OpenAndWait(MeshPort& port, const std::string& peer, std::chrono::milliseconds within,
                                       pp::amp::PortHandlers handlers = {}) {
  auto answer = std::make_shared<std::promise<PortOpenRoe>>();
  auto future = answer->get_future();
  port.Open(peer, within, std::move(handlers), [answer](PortOpenRoe r) { answer->set_value(std::move(r)); });
  if (future.wait_for(within + 5s) != std::future_status::ready) {
    return std::nullopt;
  }
  return future.get();
}

class MeshPortTest : public ::testing::Test {
protected:
  void SetUp() override { ASSERT_GE(sodium_init(), 0); }
};

// A served protocol, opened by PeerId: the reach dials the peer, Amp's port opens on its link, the frames echo.
TEST_F(MeshPortTest, AServedProtocolOpenedByPeerIdArrivesAndEchoes) {
  struct Held {
    std::mutex mu;
    std::vector<std::shared_ptr<pp::amp::ChannelSession>> sessions;
  };
  auto held = std::make_shared<Held>(); // the server's sessions: released after the nodes stop
  Node a;
  Node b;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());

  auto server = b.connectivity.Port(kEcho, pp::amp::BulkChannelPolicy());
  ASSERT_NE(server, nullptr);
  auto inbound = std::make_shared<Tally>(); // peers' PeerIds, as the server saw them arrive
  ASSERT_TRUE(server->Serve([inbound, held](pp::amp::PortChannel channel) {
    std::weak_ptr<pp::amp::ChannelSession> weak = channel.session;
    channel.session->SetFrameHandler([weak](pp::Roe<std::vector<uint8_t>> body) {
      if (auto session = weak.lock(); session && body) {
        (void)session->Send(std::move(body.value()));
      }
      return true;
    });
    inbound->Add(channel.peer_id);
    std::lock_guard lock(held->mu);
    held->sessions.push_back(std::move(channel.session));
  }));
  EXPECT_TRUE(server->IsServing());
  EXPECT_FALSE(b.connectivity.Port(kEcho, pp::amp::BulkChannelPolicy())->Serve({})) << "one server per protocol";

  ASSERT_TRUE(a.connectivity.Dial()->RegisterEndpoint(b.host.LocalPeerId(), b.LoopbackMultiaddr()));
  auto port = a.connectivity.Port(kEcho, pp::amp::BulkChannelPolicy());
  ASSERT_NE(port, nullptr);
  auto echoed = std::make_shared<Tally>();
  const auto opened = OpenAndWait(*port, b.host.LocalPeerId(), 20s,
                                  {[echoed](pp::Roe<std::vector<uint8_t>> body) {
                                     if (body) {
                                       echoed->Add(std::string(body.value().begin(), body.value().end()));
                                     }
                                     return true;
                                   },
                                   {}});
  ASSERT_TRUE(opened.has_value()) << "the open answered";
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_EQ(opened->value().peer_id, b.host.LocalPeerId());
  EXPECT_EQ(inbound->WaitFor(1, 5s), 1u);
  EXPECT_EQ(inbound->frames.front(), a.host.LocalPeerId());

  auto session = opened->value().session;
  a.host.RunOnLane([session]() { // the channel is the io lane's
    for (int i = 0; i < 5; ++i) {
      const std::string text = "frame " + std::to_string(i);
      (void)session->Send(std::vector<uint8_t>(text.begin(), text.end()));
    }
  });
  EXPECT_EQ(echoed->WaitFor(5, 10s), 5u);
  a.host.RunOnLane([&session]() {
    session->Close();
    session.reset();
  });
}

// No address for the key, and no relay to try: NoAddress, quickly (the reach's NoEndpoint, its name in the message).
TEST_F(MeshPortTest, AnUnknownPeerAnswersNoAddressQuickly) {
  Node a;
  ASSERT_TRUE(a.Start());
  auto port = a.connectivity.Port(kEcho, pp::amp::BulkChannelPolicy());
  ASSERT_NE(port, nullptr);
  const auto began = std::chrono::steady_clock::now();
  const auto opened = OpenAndWait(*port, "12D3KooWUnknownPeerForTheMeshPortTest", 20s);
  ASSERT_TRUE(opened.has_value());
  ASSERT_FALSE(*opened);
  EXPECT_EQ(opened->error().GetCode(), PortOpenErr::NoAddress) << opened->error().message;
  EXPECT_NE(opened->error().message.find("[NoEndpoint]"), std::string::npos) << opened->error().message;
  EXPECT_LT(std::chrono::steady_clock::now() - began, 5s);
}

// Not wired: no port. Detached (a stop or a rewire): every open answers LinkGone — one in flight included — and
// Serve is refused.
TEST_F(MeshPortTest, NoPortBeforeWiringAndADetachedPortAnswersLinkGone) {
  MeshConnectivity unwired;
  EXPECT_EQ(unwired.Port(kEcho, pp::amp::BulkChannelPolicy()), nullptr) << "no mesh";

  Node a;
  ASSERT_TRUE(a.Start());
  auto port = a.connectivity.Port(kEcho, pp::amp::BulkChannelPolicy());
  ASSERT_NE(port, nullptr);
  // In flight: a peer whose address answers nothing (the dial runs its budget).
  ASSERT_TRUE(a.connectivity.Dial()->RegisterEndpoint(
      "12D3KooWSilentPeerForTheMeshPortTest", "/ip4/127.0.0.1/udp/9/adp/2/p2p/12D3KooWSilentPeerForTheMeshPortTest"));
  auto answer = std::make_shared<std::promise<PortOpenRoe>>();
  auto in_flight = answer->get_future();
  port->Open("12D3KooWSilentPeerForTheMeshPortTest", 60s, {},
             [answer](PortOpenRoe r) { answer->set_value(std::move(r)); });
  std::this_thread::sleep_for(200ms); // the reach is under way

  a.connectivity.Wire(); // a rewire detaches the ports made before it
  ASSERT_EQ(in_flight.wait_for(5s), std::future_status::ready);
  const auto rewired = in_flight.get();
  ASSERT_FALSE(rewired);
  EXPECT_EQ(rewired.error().GetCode(), PortOpenErr::LinkGone) << rewired.error().message;
  EXPECT_TRUE(port->Detached());
  EXPECT_FALSE(port->Serve({})) << "a detached port serves nothing";

  const auto after = OpenAndWait(*port, "12D3KooWSilentPeerForTheMeshPortTest", 1s);
  ASSERT_TRUE(after.has_value());
  ASSERT_FALSE(*after);
  EXPECT_EQ(after->error().GetCode(), PortOpenErr::LinkGone);

  auto fresh = a.connectivity.Port(kEcho, pp::amp::BulkChannelPolicy()); // a new port for the new wiring
  ASSERT_NE(fresh, nullptr);
  EXPECT_TRUE(fresh->Serve({}));
  a.connectivity.InvalidateAsyncOps(); // the mesh is about to stop
  EXPECT_TRUE(fresh->Detached());
  EXPECT_FALSE(fresh->IsServing()) << "the detach stopped serving";
  EXPECT_EQ(a.connectivity.Port(kEcho, pp::amp::BulkChannelPolicy()), nullptr) << "unwired until the next Wire";
}

// One PortOpenErr for the whole open: the reach's failures sorted as a port's caller acts on them.
TEST(MeshPortErrTest, ReachFailuresMapToPortOpenErrs) {
  using Err = PeerReachCoordinator::Err;
  EXPECT_EQ(PortOpenErrOf(Err::Ok), PortOpenErr::Ok);
  EXPECT_EQ(PortOpenErrOf(Err::NoEndpoint), PortOpenErr::NoAddress);
  EXPECT_EQ(PortOpenErrOf(Err::BadRequest), PortOpenErr::NoAddress);
  EXPECT_EQ(PortOpenErrOf(Err::DialInBackoff), PortOpenErr::Busy);
  EXPECT_EQ(PortOpenErrOf(Err::DialBusy), PortOpenErr::Busy);
  for (const Err unreachable :
       {Err::Unavailable, Err::NoAnswer, Err::TransportFailed, Err::CircuitFailed, Err::NotConnected, Err::Generic}) {
    EXPECT_EQ(PortOpenErrOf(unreachable), PortOpenErr::Unreachable) << PeerReachErrName(unreachable);
  }
  EXPECT_EQ(PortOpenErrOf(Err::Refused), PortOpenErr::HandshakeFailed);
  EXPECT_EQ(PortOpenErrOf(Err::VersionMismatch), PortOpenErr::VersionMismatch);
  EXPECT_EQ(PortOpenErrOf(Err::Cancelled), PortOpenErr::LinkGone);
  EXPECT_STREQ(PeerReachErrName(Err::NoEndpoint), "NoEndpoint");
}

} // namespace
} // namespace pp::mesh
