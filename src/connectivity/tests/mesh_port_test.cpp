#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/MeshHostInternal.h"
#include "mesh/connectivity/MeshPort.h"
#include "mesh/testing/lane_held.h"

#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AmpRuntime.h"
#include "common/metrics/MetricsRegistry.h"
#include "crypto/MlDsa.h"
#include "common/ValueJson.h"
#include "mesh/dht/DhtRecordCodec.h"
#include "mesh/host/AmpLinkConfig.h"
#include "mesh/host/MeshHost.h"
#include "mesh/reach/PeerReachRecord.h"
#include "mesh/reach/PeerReachSelect.h"
#include "mesh/reach/PunchIntroducerWalk.h"
#include "mesh/reachability/Reachability.h"
#include "mesh/testing/host_testing.h"
#include "mesh/testing/raw_json_exchange.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace pp::mesh {
namespace {

using namespace std::chrono_literals;
using pp::amp::PortOpenErr;
using pp::amp::PortOpenRoe;
using pp::mesh::MeshPortOpenRoe;

constexpr const char* kEcho = "/pp-mesh-test/port-echo/1";

/** A mesh node as a product wires one: a MeshHost on a real loopback UDP socket, its connectivity wired. */
struct Node {
  /** With a device signer (StartWithSigner): what it was asked to sign, by shape. Outlive the host. */
  std::atomic<int> identity_signs{0};
  std::atomic<int> record_signs{0};
  MetricsRegistry metrics;
  MeshHost host{MeshExecutors{}, metrics};
  MeshConnectivity connectivity;
  /** Its ML-DSA keys (what signs its DHT record). */
  std::vector<uint8_t> secret_key;
  std::vector<uint8_t> public_key;
  /** The seeds its host starts with (MeshHostConfig::bootstrap_peers), and the addresses it advertises. */
  std::vector<std::string> seeds;
  std::vector<std::string> advertised;

  bool Start() { return StartAs(/*signer_only=*/false); }
  /** The identity as a signer alone (MeshIdentityConfig::FromSecretKey, counting): the host is given no key bytes. */
  bool StartWithSigner() { return StartAs(/*signer_only=*/true); }

  bool StartAs(const bool signer_only) {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    if (!keys) {
      return false;
    }
    secret_key.assign(keys->secret_key.begin(), keys->secret_key.end());
    public_key.assign(keys->public_key.begin(), keys->public_key.end());
    MeshHostConfig config;
    config.mesh_enabled = true;
    config.bootstrap_peers = seeds;
    config.advertise_multiaddrs = advertised;
    if (signer_only) {
      auto identity =
          MeshIdentityConfig::FromSecretKey(crypto::SecretBytes::Take(std::move(keys->secret_key)), keys->public_key);
      if (!identity) {
        return false;
      }
      config.host = std::move(*identity);
      config.host.device_signer = [this, sign = config.host.device_signer](std::span<const uint8_t> message) {
        ++(pp::amp::IsMshIdentitySignMessage(message) ? identity_signs : record_signs);
        return sign(message);
      };
    } else {
      config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
      config.host.device_ml_dsa_public_key = std::move(keys->public_key);
    }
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
std::optional<MeshPortOpenRoe> OpenAndWait(MeshPort& port, const std::string& peer, std::chrono::milliseconds within,
                                           pp::amp::PortHandlers handlers = {}) {
  auto answer = std::make_shared<std::promise<MeshPortOpenRoe>>();
  auto future = answer->get_future();
  port.Open(peer, within, std::move(handlers), [answer](MeshPortOpenRoe r) { answer->set_value(std::move(r)); });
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
  EXPECT_EQ(opened->value().channel.peer_id, b.host.LocalPeerId());
  EXPECT_EQ(opened->value().kind, PeerLinkKind::Direct) << "every open answers with the link's kind (v12)";
  EXPECT_EQ(inbound->WaitFor(1, 5s), 1u);
  EXPECT_EQ(inbound->frames.front(), a.host.LocalPeerId());

  auto session = opened->value().channel.session;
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
  auto answer = std::make_shared<std::promise<MeshPortOpenRoe>>();
  auto in_flight = answer->get_future();
  port->Open("12D3KooWSilentPeerForTheMeshPortTest", 60s, {},
             [answer](MeshPortOpenRoe r) { answer->set_value(std::move(r)); });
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

/** Open on `port` by class (the v11.3 opens: by peer with a reach request, or on a link) and wait for the answer. */
std::optional<MeshPortOpenRoe> OpenByClassAndWait(MeshPort& port, const std::string& peer,
                                                  const PeerReachRequest& request, pp::amp::ChannelClass cls,
                                                  std::chrono::milliseconds within) {
  auto answer = std::make_shared<std::promise<MeshPortOpenRoe>>();
  auto future = answer->get_future();
  port.Open(peer, request, cls, within, {}, [answer](MeshPortOpenRoe r) { answer->set_value(std::move(r)); });
  if (future.wait_for(within + 5s) != std::future_status::ready) {
    return std::nullopt;
  }
  return future.get();
}

std::optional<MeshPortOpenRoe> OpenOnLinkAndWait(MeshPort& port, pp::amp::LinkHandle link, pp::amp::ChannelClass cls,
                                                 std::chrono::milliseconds within) {
  auto answer = std::make_shared<std::promise<MeshPortOpenRoe>>();
  auto future = answer->get_future();
  port.Open(link, cls, within, {}, [answer](MeshPortOpenRoe r) { answer->set_value(std::move(r)); });
  if (future.wait_for(within + 5s) != std::future_status::ready) {
    return std::nullopt;
  }
  return future.get();
}

/** The channels a server took (their class and peer), and their sessions, kept until the test ends. */
struct Served {
  std::mutex mu;
  std::condition_variable cv;
  std::vector<pp::amp::ChannelClass> classes;
  std::vector<std::shared_ptr<pp::amp::ChannelSession>> sessions;

  pp::amp::ProtocolPort::Inbound Inbound(const std::shared_ptr<Served>& self) {
    return [self](pp::amp::PortChannel channel) {
      channel.session->SetFrameHandler([](pp::Roe<std::vector<uint8_t>>) { return true; });
      std::lock_guard lock(self->mu);
      self->classes.push_back(channel.cls);
      self->sessions.push_back(std::move(channel.session));
      self->cv.notify_all();
    };
  }
  size_t WaitFor(size_t n, std::chrono::milliseconds within) {
    std::unique_lock lock(mu);
    cv.wait_for(lock, within, [&] { return classes.size() >= n; });
    return classes.size();
  }
};

const pp::amp::PortPolicies kCall{pp::amp::ControlJsonChannelPolicy(), pp::amp::CallMediaChannelPolicy()};

// A call's control and media on one protocol id (v11.3, Amp v7.7): the control opens by PeerId with a reach request
// and a class, the media on the control's link with its own class; the server binds each with its class's policy, and
// each answer says the link is direct.
TEST_F(MeshPortTest, ControlAndMediaShareOneProtocolIdByClassAndSayTheLinksKind) {
  auto served = std::make_shared<Served>();
  Node a;
  Node b;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  EXPECT_EQ(server->Policies().size(), 2u);
  EXPECT_EQ(server->Policy().cls, pp::amp::ChannelClass::Control) << "the first is the default";
  ASSERT_TRUE(server->Serve(served->Inbound(served)));

  ASSERT_TRUE(a.connectivity.Dial()->RegisterEndpoint(b.host.LocalPeerId(), b.LoopbackMultiaddr()));
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  const auto control =
      OpenByClassAndWait(*port, b.host.LocalPeerId(), PeerReachRequest{}, pp::amp::ChannelClass::Control, 20s);
  ASSERT_TRUE(control.has_value());
  ASSERT_TRUE(*control) << control->error().message;
  EXPECT_EQ(control->value().channel.cls, pp::amp::ChannelClass::Control);
  EXPECT_EQ(control->value().kind, PeerLinkKind::Direct);

  const auto media = OpenOnLinkAndWait(*port, control->value().channel.link, pp::amp::ChannelClass::Realtime, 10s);
  ASSERT_TRUE(media.has_value());
  ASSERT_TRUE(*media) << media->error().message;
  EXPECT_EQ(media->value().channel.cls, pp::amp::ChannelClass::Realtime);
  EXPECT_EQ(media->value().channel.link, control->value().channel.link) << "on the link it named";
  EXPECT_EQ(media->value().channel.peer_id, b.host.LocalPeerId());
  EXPECT_EQ(media->value().kind, PeerLinkKind::Direct);

  ASSERT_EQ(served->WaitFor(2, 5s), 2u);
  {
    std::lock_guard lock(served->mu);
    EXPECT_EQ(served->classes[0], pp::amp::ChannelClass::Control);
    EXPECT_EQ(served->classes[1], pp::amp::ChannelClass::Realtime) << "the inbound took its own class's policy";
    // PortChannel::cls is the class Amp bound the session with (its class's policy): Amp's contract, read here
    // instead of its mux (v12). Each was handed over bound.
    for (const auto& session : served->sessions) {
      ASSERT_NE(session, nullptr);
      EXPECT_FALSE(session->IsClosed());
    }
  }

  // A class this port has no policy for: Refused at once.
  const auto bulk = OpenOnLinkAndWait(*port, control->value().channel.link, pp::amp::ChannelClass::Bulk, 5s);
  ASSERT_TRUE(bulk.has_value());
  ASSERT_FALSE(*bulk);
  EXPECT_EQ(bulk->error().GetCode(), PortOpenErr::Refused) << bulk->error().message;

  auto sessions = std::vector<std::shared_ptr<pp::amp::ChannelSession>>{control->value().channel.session,
                                                                        media->value().channel.session};
  a.host.RunOnLane([&sessions]() { sessions.clear(); }); // the channels are the io lane's
}

// The caller's reach knobs reach the reach: exclude_direct (relay only) to a peer this node can dial directly, with no
// relay to go through, fails — the open never takes the direct link — and the same open without it goes direct.
TEST_F(MeshPortTest, TheReachRequestsKnobsPassThroughAndRelayOnlyNeverGoesDirect) {
  auto served = std::make_shared<Served>();
  Node a;
  Node b;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));
  ASSERT_TRUE(a.connectivity.Dial()->RegisterEndpoint(b.host.LocalPeerId(), b.LoopbackMultiaddr()));
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);

  PeerReachRequest relay_only;
  relay_only.exclude_direct = true;
  const auto refused = OpenByClassAndWait(*port, b.host.LocalPeerId(), relay_only, pp::amp::ChannelClass::Control, 5s);
  ASSERT_TRUE(refused.has_value());
  ASSERT_FALSE(*refused) << "relay only, and no relay: no channel";
  EXPECT_EQ(served->WaitFor(1, 200ms), 0u) << "nothing opened on a direct link";
  EXPECT_FALSE(a.connectivity.Dial()->IsConnected(b.host.LocalPeerId())) << "the reach never dialed direct";

  const auto direct =
      OpenByClassAndWait(*port, b.host.LocalPeerId(), PeerReachRequest{}, pp::amp::ChannelClass::Control, 20s);
  ASSERT_TRUE(direct.has_value());
  ASSERT_TRUE(*direct) << direct->error().message;
  EXPECT_EQ(direct->value().kind, PeerLinkKind::Direct);
  EXPECT_EQ(served->WaitFor(1, 5s), 1u);

  // Relay only with the direct link up: still no channel on it.
  const auto still = OpenByClassAndWait(*port, b.host.LocalPeerId(), relay_only, pp::amp::ChannelClass::Control, 5s);
  ASSERT_TRUE(still.has_value());
  EXPECT_FALSE(*still) << "a relay-only open never lands on the direct link";
  EXPECT_EQ(served->WaitFor(2, 200ms), 1u);

  auto session = direct->value().channel.session;
  a.host.RunOnLane([&session]() { session.reset(); });
}

/** An audience of the host's contacts alone (MeshHost::SetAddressDisclosure), holding `contacts`. */
void PublishContacts(AddressDisclosureGate& gate, std::vector<std::string> contacts) {
  AddressDisclosurePolicy policy;
  policy.audience = DirectAudience::Contacts;
  policy.contacts.insert(contacts.begin(), contacts.end());
  gate.Publish(std::move(policy));
}

// A plain open (Reach mode) toward a peer outside the host's audience, with its direct address registered and no
// relay: the reach starts no direct dial, so the open fails and no link comes up. The same open for a third party goes
// direct.
TEST_F(MeshPortTest, APlainOpenTowardAPeerOutsideTheAudienceStartsNoDirectDial) {
  auto served = std::make_shared<Served>();
  Node a;
  Node b;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  AddressDisclosureGate gate;
  PublishContacts(gate, {});
  a.host.SetAddressDisclosure(&gate);
  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));
  ASSERT_TRUE(a.connectivity.Dial()->RegisterEndpoint(b.host.LocalPeerId(), b.LoopbackMultiaddr()));
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  const std::string peer = b.host.LocalPeerId();

  const auto refused = OpenByClassAndWait(*port, peer, PeerReachRequest{}, pp::amp::ChannelClass::Control, 20s);
  ASSERT_TRUE(refused.has_value());
  ASSERT_FALSE(*refused) << "no relay: no channel";
  EXPECT_EQ(served->WaitFor(1, 200ms), 0u);
  EXPECT_FALSE(port->IsConnected(peer)) << "a direct link came up";

  // The same device as a third party (a service the caller dials for its own needs): the gate does not hold it.
  PeerReachRequest service;
  service.role = PeerReachRole::ThirdParty;
  const auto third = OpenByClassAndWait(*port, peer, service, pp::amp::ChannelClass::Control, 20s);
  ASSERT_TRUE(third.has_value());
  ASSERT_TRUE(*third) << third->error().message;
  EXPECT_EQ(third->value().kind, PeerLinkKind::Direct);
  a.host.SetAddressDisclosure(nullptr);
  auto session = third->value().channel.session;
  a.host.RunOnLane([&session]() { session.reset(); });
}

// The dial registry a product reaches through (MeshConnectivity::Dial) holds the audience too: its EnsureAssociation
// refuses a peer outside it (DialErr::OutsideAudience) and dials nothing; asked for a ThirdParty, it dials.
TEST_F(MeshPortTest, TheDialRegistryDialsAPeerOutsideTheAudienceOnlyAsAThirdParty) {
  Node a;
  Node b;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  AddressDisclosureGate gate;
  PublishContacts(gate, {});
  a.host.SetAddressDisclosure(&gate);
  const std::string peer = b.host.LocalPeerId();
  ASSERT_TRUE(a.host.AmpGuest()->RegisterEndpoint(peer, b.LoopbackMultiaddr()));
  IDialRegistry* dial = a.connectivity.Dial();
  ASSERT_NE(dial, nullptr);
  const auto dial_once = [&](std::optional<PeerReachRole> role) {
    auto answer = std::make_shared<std::promise<DialRoe>>();
    auto told = [answer](DialRoe r) { answer->set_value(std::move(r)); };
    if (role) {
      dial->EnsureAssociation(peer, *role, std::move(told));
    } else {
      dial->EnsureAssociation(peer, std::move(told));
    }
    auto future = answer->get_future();
    if (future.wait_for(15s) != std::future_status::ready) {
      return DialRoe(DialFailure::Of(DialErr::Generic, "no answer"));
    }
    return future.get();
  };

  const DialRoe refused = dial_once(std::nullopt);
  ASSERT_FALSE(refused);
  EXPECT_EQ(refused.error().GetCode(), DialErr::OutsideAudience) << refused.error().message;
  const DialRoe as_peer = dial_once(PeerReachRole::Peer);
  ASSERT_FALSE(as_peer);
  EXPECT_EQ(as_peer.error().GetCode(), DialErr::OutsideAudience) << as_peer.error().message;
  std::this_thread::sleep_for(300ms);
  EXPECT_FALSE(dial->IsConnected(peer)) << "a refused dial dialled";

  const DialRoe dialled = dial_once(PeerReachRole::ThirdParty);
  ASSERT_TRUE(dialled) << dialled.error().message;
  for (int i = 0; i < 40 && !dial->IsConnected(peer); ++i) {
    std::this_thread::sleep_for(50ms);
  }
  EXPECT_TRUE(dial->IsConnected(peer));
  a.host.SetAddressDisclosure(nullptr);
}

// A contact outside the audience is a peer: an introducer reads the asker's addresses, so the punch walk never asks
// it, linked or not, and never dials it for that. A seed is a third party and is asked as any introducer, the same
// device too.
TEST_F(MeshPortTest, AContactOutsideTheAudienceIsNeverAskedToIntroduceAndASeedIs) {
  Node a;
  Node c;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(c.Start());
  const std::string target = "12D3KooWAudienceFloorTargetOfTheWalk";
  const std::string contact = c.host.LocalPeerId();
  AddressDisclosureGate gate;
  PublishContacts(gate, {target});
  a.host.SetAddressDisclosure(&gate);
  ASSERT_TRUE(a.host.RegisterEndpoint(contact, c.LoopbackMultiaddr()));
  MeshPunchIntroducers introducers{{contact}, {}};
  PunchIntroducerWalk walk;
  walk.SetDeps({[&a]() { return &a.host; }, [&introducers]() { return introducers; }, {}});
  const auto walk_once = [&](const std::string& toward = "12D3KooWAudienceFloorTargetOfTheWalk",
                             PeerReachRole role = PeerReachRole::Peer) {
    auto answer = std::make_shared<std::promise<PunchIntroducerWalk::WalkRoe>>();
    a.host.RunOnLane([&walk, toward, role, answer]() {
      walk.TryColdPunchAsync(
          toward, [answer](PunchIntroducerWalk::WalkRoe r) { answer->set_value(std::move(r)); }, role);
    });
    auto future = answer->get_future();
    if (future.wait_for(15s) != std::future_status::ready) {
      return PunchIntroducerWalk::WalkRoe(
          PunchIntroducerWalk::Failure::Of(PunchIntroducerWalk::Err::Generic, "no answer"));
    }
    return future.get();
  };

  const auto unlinked = walk_once();
  ASSERT_FALSE(unlinked);
  EXPECT_EQ(unlinked.error().GetCode(), PunchIntroducerWalk::Err::NoIntroducer) << unlinked.error().message;
  std::this_thread::sleep_for(300ms);
  EXPECT_FALSE(a.connectivity.Dial()->IsConnected(contact)) << "the contact was dialled to introduce";

  // Linked now (it dialled in, here by hand): still not asked.
  ASSERT_TRUE(c.host.RegisterEndpoint(a.host.LocalPeerId(), a.LoopbackMultiaddr()));
  test::EnsureAssociation(c.host, a.host.LocalPeerId(), [](pp::amp::LinkRoe) {});
  for (int i = 0; i < 100 && !a.connectivity.Dial()->IsConnected(contact); ++i) {
    std::this_thread::sleep_for(50ms);
  }
  ASSERT_TRUE(a.connectivity.Dial()->IsConnected(contact));
  const auto linked = walk_once();
  ASSERT_FALSE(linked);
  EXPECT_EQ(linked.error().GetCode(), PunchIntroducerWalk::Err::NoIntroducer) << linked.error().message;

  // The same device as a seed: asked. It knows no target, so the walk is exhausted.
  introducers.seed_peer_ids = {contact};
  const auto as_seed = walk_once();
  ASSERT_FALSE(as_seed);
  EXPECT_EQ(as_seed.error().GetCode(), PunchIntroducerWalk::Err::IntroducersExhausted) << as_seed.error().message;

  // A target outside the audience: refused as a Peer before any introducer is asked; as a third party (a hop), walked.
  const std::string outside = "12D3KooWAudienceFloorHopOutsideTheAudience";
  const auto held = walk_once(outside);
  ASSERT_FALSE(held);
  EXPECT_EQ(held.error().GetCode(), PunchIntroducerWalk::Err::OutsideAudience) << held.error().message;
  const auto hop = walk_once(outside, PeerReachRole::ThirdParty);
  ASSERT_FALSE(hop);
  EXPECT_EQ(hop.error().GetCode(), PunchIntroducerWalk::Err::IntroducersExhausted) << hop.error().message;
  a.host.SetAddressDisclosure(nullptr);
}

// With no introducer left, the walk hands this node's candidates to the consumer's signaling punch. Toward a peer
// outside the audience that is refused (OutsideAudience) and the signaling punch is never called; toward the same
// target as a third party, it is.
TEST_F(MeshPortTest, AWalkTowardAPeerOutsideTheAudienceNeverCallsTheSignalingPunch) {
  Node a;
  ASSERT_TRUE(a.Start());
  AddressDisclosureGate gate;
  PublishContacts(gate, {});
  a.host.SetAddressDisclosure(&gate);
  const std::string target = "12D3KooWAudienceFloorSignalingTarget";
  PunchIntroducerWalk walk;
  walk.SetDeps({[&a]() { return &a.host; }, []() { return MeshPunchIntroducers{}; }, {}});
  auto signaled = std::make_shared<std::atomic<int>>(0);
  walk.SetSignalingPunch(
      [signaled](const std::string&, const std::vector<std::string>&, std::function<void(Roe<void>)> on_done) {
        signaled->fetch_add(1);
        on_done(Roe<void>());
      });
  const auto walk_once = [&](PeerReachRole role) {
    auto answer = std::make_shared<std::promise<PunchIntroducerWalk::WalkRoe>>();
    a.host.RunOnLane([&walk, &target, role, answer]() {
      walk.TryColdPunchAsync(
          target, [answer](PunchIntroducerWalk::WalkRoe r) { answer->set_value(std::move(r)); }, role);
    });
    auto future = answer->get_future();
    if (future.wait_for(15s) != std::future_status::ready) {
      return PunchIntroducerWalk::WalkRoe(
          PunchIntroducerWalk::Failure::Of(PunchIntroducerWalk::Err::Generic, "no answer"));
    }
    return future.get();
  };

  const auto held = walk_once(PeerReachRole::Peer);
  ASSERT_FALSE(held);
  EXPECT_EQ(held.error().GetCode(), PunchIntroducerWalk::Err::OutsideAudience) << held.error().message;
  EXPECT_EQ(signaled->load(), 0) << "the signaling punch was handed a peer outside the audience";

  const auto third = walk_once(PeerReachRole::ThirdParty);
  EXPECT_TRUE(third) << third.error().message;
  EXPECT_EQ(signaled->load(), 1);
  a.host.SetAddressDisclosure(nullptr);
}

// Warm looks no peer outside the audience up, and a mark with no link dials nothing; as a third party, the same Warm
// finds the peer through the DHT.
TEST_F(MeshPortTest, WarmLooksUpNoPeerOutsideTheAudience) {
  Node s;
  Node a;
  Node b;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  const auto dht_config = [](Node& node, std::vector<std::string> query, bool participate) {
    AmpDhtProtocolConfig config;
    config.local_peer_id = node.host.LocalPeerId();
    config.listen_multiaddrs = {node.LoopbackMultiaddr()};
    config.current_listen_multiaddrs = [ma = node.LoopbackMultiaddr()]() { return std::vector<std::string>{ma}; };
    config.device_signing_secret = node.secret_key;
    config.device_signing_public = node.public_key;
    config.query_peer_keys = std::move(query);
    config.participate = participate;
    node.host.ConfigureAmpDht(std::move(config));
  };
  dht_config(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  dht_config(b, {s.host.LocalPeerId()}, true);
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  dht_config(a, {s.host.LocalPeerId()}, false);
  const std::string peer = b.host.LocalPeerId();
  const auto s_holds = [&]() {
    for (const PeerRoutingRecord& record : s.host.DhtNodes()) {
      if (record.peer_id == peer) {
        return true;
      }
    }
    return false;
  };
  for (int i = 0; i < 100 && !s_holds(); ++i) {
    std::this_thread::sleep_for(100ms);
  }
  ASSERT_TRUE(s_holds());
  AddressDisclosureGate gate;
  PublishContacts(gate, {});
  a.host.SetAddressDisclosure(&gate);

  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  port->Warm(peer);
  std::this_thread::sleep_for(3s);
  EXPECT_FALSE(a.connectivity.Dial()->IsDialable(peer)) << "Warm looked the peer up";
  port->ClearWarm(peer);

  // As a third party the gate does not hold it: Warm looks it up.
  port->Warm(peer, PeerReachRole::ThirdParty);
  for (int i = 0; i < 100 && !a.connectivity.Dial()->IsDialable(peer); ++i) {
    std::this_thread::sleep_for(100ms);
  }
  EXPECT_TRUE(a.connectivity.Dial()->IsDialable(peer)) << "as a third party, Warm looked it up";
  port->ClearWarm(peer);

  // An address known now, and no link: a Peer's Warm brings none up (Amp's mark dials nothing).
  port->Warm(peer);
  std::this_thread::sleep_for(2s);
  EXPECT_FALSE(a.connectivity.Dial()->IsConnected(peer)) << "Warm dialled the peer";
  port->ClearWarm(peer);
  a.host.SetAddressDisclosure(nullptr);
}

// The disclosure gate's mode (v12): ExistingLinkOnly opens on a link that is up, or answers NoAddress at once and dials
// nothing — even with an address registered (a peer outside the audience). Once a reach made the link, it opens there.
TEST_F(MeshPortTest, ExistingLinkOnlyNeverDialsAndOpensOnALinkThatIsUp) {
  auto served = std::make_shared<Served>();
  Node a;
  Node b;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));
  ASSERT_TRUE(a.host.AmpGuest()->RegisterEndpoint(b.host.LocalPeerId(), b.LoopbackMultiaddr())); // at once
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  const std::string peer = b.host.LocalPeerId();

  PeerReachRequest existing;
  existing.mode = PeerReachMode::ExistingLinkOnly;
  EXPECT_TRUE(port->HasEndpoint(peer)) << "an address is registered: still no way in for it";
  const auto began = std::chrono::steady_clock::now();
  const auto refused = OpenByClassAndWait(*port, peer, existing, pp::amp::ChannelClass::Control, 10s);
  ASSERT_TRUE(refused.has_value());
  ASSERT_FALSE(*refused);
  EXPECT_EQ(refused->error().GetCode(), PortOpenErr::NoAddress) << refused->error().message;
  EXPECT_LT(std::chrono::steady_clock::now() - began, 2s) << "at once";
  std::this_thread::sleep_for(200ms);
  EXPECT_FALSE(port->IsConnected(peer)) << "nothing dialed";
  EXPECT_EQ(served->WaitFor(1, 100ms), 0u);

  const auto dialed = OpenByClassAndWait(*port, peer, PeerReachRequest{}, pp::amp::ChannelClass::Control, 20s);
  ASSERT_TRUE(dialed.has_value());
  ASSERT_TRUE(*dialed) << dialed->error().message;
  EXPECT_EQ(dialed->value().kind, PeerLinkKind::Direct);
  EXPECT_EQ(dialed->value().channel.peer_id, peer);
  EXPECT_TRUE(port->IsConnected(peer));
  EXPECT_TRUE(port->IsReachable(peer));
  EXPECT_TRUE(port->HasEndpoint(peer));
  EXPECT_EQ(port->PreferredMultiaddr(peer), b.LoopbackMultiaddr());
  EXPECT_EQ(port->LinkSnapshot(peer).phase, pp::amp::PeerLinkPhase::Connected);

  const auto reused = OpenByClassAndWait(*port, peer, existing, pp::amp::ChannelClass::Control, 10s);
  ASSERT_TRUE(reused.has_value());
  ASSERT_TRUE(*reused) << reused->error().message;
  EXPECT_EQ(reused->value().kind, PeerLinkKind::Direct);
  EXPECT_EQ(served->WaitFor(2, 5s), 2u);

  auto first = dialed->value().channel.session;
  auto second = reused->value().channel.session;
  a.host.RunOnLane([&first, &second]() {
    first.reset();
    second.reset();
  });
}

// An existing-link-only open goes by the link its reach found and starts no dial: a link that goes after the reach
// settled and before Amp's open runs answers NoAddress, and the peer's registered address is not dialed.
TEST_F(MeshPortTest, AnExistingLinkOnlyOpenWhoseLinkGoesBeforeItsOpenRunsAnswersNoAddressAndDialsNothing) {
  auto served = std::make_shared<Served>();
  Node a;
  Node b;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));
  ASSERT_TRUE(a.host.AmpGuest()->RegisterEndpoint(b.host.LocalPeerId(), b.LoopbackMultiaddr()));
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  const std::string peer = b.host.LocalPeerId();
  const auto dialed = OpenByClassAndWait(*port, peer, PeerReachRequest{}, pp::amp::ChannelClass::Control, 20s);
  ASSERT_TRUE(dialed.has_value());
  ASSERT_TRUE(*dialed) << dialed->error().message;
  ASSERT_EQ(served->WaitFor(1, 5s), 1u);
  auto first = dialed->value().channel.session;
  a.host.RunOnLane([&first]() { first.reset(); });
  ASSERT_TRUE(port->IsConnected(peer));

  auto& runtime = MeshHostInternal::Amp(a.host)->Runtime();
  PeerReachRequest existing;
  existing.mode = PeerReachMode::ExistingLinkOnly;
  auto answer = std::make_shared<std::promise<MeshPortOpenRoe>>();
  auto future = answer->get_future();
  a.host.RunOnLane([&]() {
    port->Open(peer, existing, pp::amp::ChannelClass::Control, 10s, {},
               [answer](MeshPortOpenRoe r) { answer->set_value(std::move(r)); });
    // Behind the open's first task, before its reach: a busy lane, so the Amp step its check posts waits past this
    // turn, and the link torn down at this turn's end, after the check.
    runtime.PostToIo([&runtime, peer]() {
      for (int i = 0; i < 40; ++i) {
        runtime.PostToIo([] {});
      }
      (void)runtime.RequestDropLink(peer);
    });
  });
  ASSERT_EQ(future.wait_for(15s), std::future_status::ready);
  const MeshPortOpenRoe opened = future.get();
  ASSERT_FALSE(opened) << "answered with a channel";
  EXPECT_EQ(opened.error().GetCode(), PortOpenErr::NoAddress) << opened.error().message;
  std::this_thread::sleep_for(300ms);
  EXPECT_FALSE(port->IsConnected(peer)) << "a link to the peer came up";
  EXPECT_NE(port->LinkSnapshot(peer).phase, pp::amp::PeerLinkPhase::Dialing);
  EXPECT_EQ(served->WaitFor(2, 100ms), 1u) << "the peer took a second channel";
}

// An open toward a peer outside the audience goes on the link its reach settled on, never by key: a link that goes
// after the reach settled and before Amp's open runs answers LinkGone, and the peer's registered address is not
// dialled.
TEST_F(MeshPortTest, AnOpenTowardAPeerOutsideTheAudienceWhoseLinkGoesBeforeItsOpenRunsDialsNothing) {
  auto served = std::make_shared<Served>();
  Node a;
  Node b;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));
  ASSERT_TRUE(a.host.AmpGuest()->RegisterEndpoint(b.host.LocalPeerId(), b.LoopbackMultiaddr()));
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  const std::string peer = b.host.LocalPeerId();
  const auto dialed = OpenByClassAndWait(*port, peer, PeerReachRequest{}, pp::amp::ChannelClass::Control, 20s);
  ASSERT_TRUE(dialed.has_value());
  ASSERT_TRUE(*dialed) << dialed->error().message;
  ASSERT_EQ(served->WaitFor(1, 5s), 1u);
  auto first = dialed->value().channel.session;
  a.host.RunOnLane([&first]() { first.reset(); });
  ASSERT_TRUE(port->IsConnected(peer));
  AddressDisclosureGate gate;
  PublishContacts(gate, {});
  a.host.SetAddressDisclosure(&gate);

  // On the link that is up: the open is answered there.
  const auto on_link = OpenByClassAndWait(*port, peer, PeerReachRequest{}, pp::amp::ChannelClass::Control, 10s);
  ASSERT_TRUE(on_link.has_value());
  ASSERT_TRUE(*on_link) << on_link->error().message;
  ASSERT_EQ(served->WaitFor(2, 5s), 2u);
  auto second = on_link->value().channel.session;
  a.host.RunOnLane([&second]() { second.reset(); });

  auto& runtime = MeshHostInternal::Amp(a.host)->Runtime();
  auto answer = std::make_shared<std::promise<MeshPortOpenRoe>>();
  auto future = answer->get_future();
  a.host.RunOnLane([&]() {
    port->Open(peer, PeerReachRequest{}, pp::amp::ChannelClass::Control, 10s, {},
               [answer](MeshPortOpenRoe r) { answer->set_value(std::move(r)); });
    // As in the ExistingLinkOnly row above: the link torn down after the open's check, before its Amp step.
    runtime.PostToIo([&runtime, peer]() {
      for (int i = 0; i < 40; ++i) {
        runtime.PostToIo([] {});
      }
      (void)runtime.RequestDropLink(peer);
    });
  });
  ASSERT_EQ(future.wait_for(15s), std::future_status::ready);
  const MeshPortOpenRoe opened = future.get();
  ASSERT_FALSE(opened) << "answered with a channel";
  EXPECT_EQ(opened.error().GetCode(), PortOpenErr::LinkGone) << opened.error().message;
  std::this_thread::sleep_for(300ms);
  EXPECT_FALSE(port->IsConnected(peer)) << "a link to the peer came up";
  EXPECT_NE(port->LinkSnapshot(peer).phase, pp::amp::PeerLinkPhase::Dialing);
  EXPECT_EQ(served->WaitFor(3, 100ms), 2u) << "the peer took a third channel";
  a.host.SetAddressDisclosure(nullptr);
}

// Published (MeshHost::PublishLinkState, as a product's mesh owner turns it on), a port's link-state reads never wait
// for the lane: while another thread holds the lane's turn, a send path asking whether its peer is up still gets its
// answer, from Amp's published views (pp-cpp-amp's off-lane reads).
TEST_F(MeshPortTest, PublishedAPortsLinkReadsNeverWaitForTheLane) {
  auto served = std::make_shared<Served>();
  Node a;
  Node b;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  a.host.PublishLinkState();
  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));
  ASSERT_TRUE(a.host.AmpGuest()->RegisterEndpoint(b.host.LocalPeerId(), b.LoopbackMultiaddr()));
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  const std::string peer = b.host.LocalPeerId();
  const auto dialed = OpenByClassAndWait(*port, peer, PeerReachRequest{}, pp::amp::ChannelClass::Control, 20s);
  ASSERT_TRUE(dialed.has_value());
  ASSERT_TRUE(*dialed) << dialed->error().message;

  auto& runtime = MeshHostInternal::Amp(a.host)->Runtime();
  bool connected = false;
  EXPECT_TRUE(test::AnswersWhileTheLaneIsHeld(
      runtime, [&] { return port->IsConnected(peer); }, connected))
      << "IsConnected waited for the lane's turn";
  EXPECT_TRUE(connected);
  bool reachable = false;
  EXPECT_TRUE(test::AnswersWhileTheLaneIsHeld(
      runtime, [&] { return port->IsReachable(peer); }, reachable))
      << "IsReachable waited for the lane's turn";
  EXPECT_TRUE(reachable);

  auto channel = dialed->value().channel.session;
  a.host.RunOnLane([&channel]() { channel.reset(); });
}

// The off-lane reporter of the next test: the one reader it watches is told, as it is about to wait for the lane's turn
// inside its read, and is parked there until let go.
std::atomic<std::thread::id> g_reader{};
std::promise<void>* g_parked = nullptr;
std::shared_future<void> g_let_go;
void ParkTheReader(pp::amp::IoLaneMutex::CallSite /*where*/) {
  if (std::this_thread::get_id() != g_reader.load()) {
    return;
  }
  g_reader.store(std::thread::id{}); // once
  g_parked->set_value();
  g_let_go.wait();
}

/**
 * A reader asks A's port about B, the link state unpublished, while a turn runs: it is parked inside its read, its
 * guest taken, as it is about to wait for that turn. Then `edge` runs on another thread and detaches A's ports: it must
 * not return before the read let go (MeshPort's read gate, v14.9), and must not deadlock against the read either (an
 * edge waits off the lane). While it waits, a read made on A's lane finishes (it waits for nothing the stop holds). A
 * read after the detach answers false and touches nothing.
 */
void CheckTheEdgeWaitsForAReadInFlight(Node& a, Node& b, const std::function<void()>& edge) {
  auto served = std::make_shared<Served>();
  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));
  ASSERT_TRUE(a.host.AmpGuest()->RegisterEndpoint(b.host.LocalPeerId(), b.LoopbackMultiaddr()));
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  const std::string peer = b.host.LocalPeerId();
  const auto dialed = OpenByClassAndWait(*port, peer, PeerReachRequest{}, pp::amp::ChannelClass::Control, 20s);
  ASSERT_TRUE(dialed.has_value());
  ASSERT_TRUE(*dialed) << dialed->error().message;
  auto channel = dialed->value().channel.session;
  a.host.RunOnLane([&channel]() { channel.reset(); });

  std::promise<void> parked;
  std::promise<void> let_go;
  g_parked = &parked;
  g_let_go = let_go.get_future().share();
  bool connected = false;
  std::thread reader;
  {
    const test::LaneHeld held(MeshHostInternal::Amp(a.host)->Runtime()); // a turn runs: the read must wait for it
    pp::amp::IoLaneMutex::SetOffLaneReporter(&ParkTheReader);
    reader = std::thread([&] {
      g_reader.store(std::this_thread::get_id());
      connected = port->IsConnected(peer);
    });
    parked.get_future().wait();
  } // the lane goes on; the reader stays parked inside its read

  std::promise<void> returned;
  auto edge_done = returned.get_future();
  std::thread edger([&] {
    edge();
    returned.set_value();
  });
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  while (!port->Detached() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_TRUE(port->Detached()) << "the edge detached the port";
  EXPECT_EQ(edge_done.wait_for(200ms), std::future_status::timeout)
      << "the edge returned while a read was still in the runtime";

  // The drain waits for the parked read. A read made on A's lane now, as any thread may, must not wait for the drain:
  // the parked read needs that lane's turn, so a lane held back by the drain would never let it go.
  auto lane_read = std::make_shared<std::promise<bool>>();
  auto lane_answer = lane_read->get_future();
  a.host.IoLane()->Post([port, peer, lane_read] { lane_read->set_value(port->IsConnected(peer)); });
  const bool lane_read_ended = lane_answer.wait_for(10s) == std::future_status::ready;
  EXPECT_TRUE(lane_read_ended) << "a read on the lane waited for the drain";
  if (lane_read_ended) {
    EXPECT_FALSE(lane_answer.get()) << "the port is detached: the read on the lane touched nothing";
  }

  let_go.set_value();
  if (edge_done.wait_for(10s) != std::future_status::ready) {
    // The edge and the read wait for each other: nothing can end this process cleanly now.
    ADD_FAILURE() << "the edge and the read in flight deadlocked";
    std::fflush(nullptr);
    std::_Exit(1);
  }
  reader.join();
  edger.join();
  pp::amp::IoLaneMutex::SetOffLaneReporter(nullptr);
  EXPECT_TRUE(connected) << "the read in flight answered from the runtime, still there";
  EXPECT_FALSE(port->IsConnected(peer)) << "a read after the detach answers false";
  EXPECT_EQ(port->LinkSnapshot(peer).phase, pp::amp::PeerLinkSnapshot{}.phase);
}

// The stop's InvalidateAsyncOps: the mesh's stop, which comes next, never frees the runtime under a read.
TEST_F(MeshPortTest, TheStopWaitsForAReadInFlight) {
  Node a;
  Node b;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  CheckTheEdgeWaitsForAReadInFlight(a, b, [&a] { a.connectivity.InvalidateAsyncOps(); });
}

/** The dial registry's answers to EnsureAssociation, counted; held by each callback, so a late one finds it. */
struct DialAnswers {
  std::mutex mu;
  std::condition_variable cv;
  int count = 0;

  DialCb Counting(const std::shared_ptr<DialAnswers>& self) {
    return [self](DialRoe) {
      std::lock_guard lock(self->mu);
      ++self->count;
      self->cv.notify_all();
    };
  }
  bool WaitFor(const int n) {
    std::unique_lock lock(mu);
    return cv.wait_for(lock, 10s, [&] { return count >= n; });
  }
};

/** Kinds of call that post to the Amp io, one each (PostOneOf). */
constexpr int kDialPostKinds = 7;

/**
 * The registry's posting call of kind `kind` for round `n`: a registration is for "key-<n>", the rest are for peers
 * with no address ("none-<n>").
 */
void PostOneOf(IDialRegistry& dial, const int kind, const std::string& n, const std::string& at,
               const std::shared_ptr<DialAnswers>& answers) {
  switch (kind) {
    case 0:
      ASSERT_TRUE(dial.RegisterEndpoints("key-" + n, {at}));
      break;
    case 1:
      ASSERT_TRUE(dial.RegisterEndpoint("key-" + n, at));
      break;
    case 2:
      dial.ClearDialBackoff("none-" + n);
      break;
    case 3:
      dial.CutDialNotNamed("none-" + n, {at});
      break;
    case 4:
      dial.AbortInflightDial("none-" + n);
      break;
    case 5:
      dial.DropLink("none-" + n);
      break;
    default:
      dial.EnsureAssociation("none-" + n, PeerReachRole::ThirdParty, answers->Counting(answers));
      break;
  }
}

/**
 * What the dial registry posts runs on the Amp io, after the call that made it: `lets_go` lets the registry go while
 * the transport runs, just after one such call, in rounds (each followed by a rewire, which makes the next), each kind
 * of call in turn. Each runs as asked: the registrations are in the dial book after, read through the registry made
 * last, and each dial is answered.
 */
void PostJustBeforeTheDialRegistryGoes(const std::function<void(MeshConnectivity&)>& lets_go) {
  Node a;
  Node b;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  constexpr int kRounds = 30 * kDialPostKinds;
  const auto answers = std::make_shared<DialAnswers>();
  for (int i = 0; i < kRounds; ++i) {
    IDialRegistry* dial = a.connectivity.Dial();
    ASSERT_NE(dial, nullptr) << i;
    PostOneOf(*dial, i % kDialPostKinds, std::to_string(i), b.LoopbackMultiaddr(), answers);
    lets_go(a.connectivity);
    a.connectivity.Wire();
  }
  // The lane runs its posts in order: once this one ran, so did every post above.
  const auto ran = std::make_shared<std::promise<void>>();
  a.host.IoLane()->Post([ran] { ran->set_value(); });
  ASSERT_EQ(ran->get_future().wait_for(10s), std::future_status::ready);
  IDialRegistry* dial = a.connectivity.Dial();
  ASSERT_NE(dial, nullptr);
  for (int i = 0; i < kRounds; ++i) {
    if (i % kDialPostKinds < 2) {
      EXPECT_TRUE(dial->IsDialable("key-" + std::to_string(i))) << i;
    }
  }
  EXPECT_TRUE(answers->WaitFor(kRounds / kDialPostKinds)) << answers->count;
}

// A capability refresh: the registry is reset while the transport runs.
TEST_F(MeshPortTest, WhatTheDialRegistryPostsJustBeforeAResetRunsAsAsked) {
  PostJustBeforeTheDialRegistryGoes([](MeshConnectivity& m) { m.ResetDialRegistry(); });
}

// An owner's teardown while wired.
TEST_F(MeshPortTest, WhatTheDialRegistryPostsJustBeforeAClearRunsAsAsked) {
  PostJustBeforeTheDialRegistryGoes([](MeshConnectivity& m) { m.Clear(); });
}

/**
 * A node's way down (Node::Stop: the mesh stops, then ResetAfterMeshStop and Clear) just after each kind of posting
 * call, five times each. What the runtime runs before it goes acts on links the host has not freed (it frees them after
 * it); what its queue holds at its stop goes with it unrun (Amp's stop drops the queue), a dial among them unanswered.
 * Whether the pump took its turn before the stop is timing, so the row counts no answers: it shows nothing acting on
 * links that went.
 */
TEST_F(MeshPortTest, WhatTheDialRegistryPostsJustBeforeTheMeshStopsRunsOrGoesWithTheRuntime) {
  Node b;
  ASSERT_TRUE(b.Start());
  const auto answers = std::make_shared<DialAnswers>();
  for (int i = 0; i < 5 * kDialPostKinds; ++i) {
    Node a;
    ASSERT_TRUE(a.Start()) << i;
    IDialRegistry* dial = a.connectivity.Dial();
    ASSERT_NE(dial, nullptr) << i;
    PostOneOf(*dial, i % kDialPostKinds, std::to_string(i), b.LoopbackMultiaddr(), answers);
    a.Stop();
  }
}

// An owner's teardown (Clear) detaches the ports inside its own edge, on the lane: it waits for their reads after that
// edge, off the lane, where the read can still take the lane's turn.
TEST_F(MeshPortTest, AClearWaitsForAReadInFlightOffTheLane) {
  Node a;
  Node b;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  CheckTheEdgeWaitsForAReadInFlight(a, b, [&a] { a.connectivity.Clear(); });
}

// Rewired onto another mesh without a reset, the old mesh's ports are detached on its lane and their reads end before
// the rewire returns: the old mesh may stop next.
TEST_F(MeshPortTest, ARewireOntoAnotherMeshWaitsForTheOldPortsReads) {
  Node other; // outlives `a`, whose connectivity ends up wired to it
  Node a;
  Node b;
  ASSERT_TRUE(other.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  CheckTheEdgeWaitsForAReadInFlight(a, b, [&a, &other] {
    MeshConnectivityDeps deps;
    deps.mesh = [&other]() { return &other.host; };
    a.connectivity.SetDeps(std::move(deps));
    a.connectivity.Wire();
  });
}

// No address for a peer: the open looks it up in the DHT first (what an app did itself before an invite). B
// publishes its record at S; A, which knows only S, opens to B by PeerId, finds B's address there and goes direct.
// With the app's policy off, the same open answers NoAddress.
TEST_F(MeshPortTest, AnOpenLooksAPeerWithNoAddressUpInTheDht) {
  auto served = std::make_shared<Served>();
  Node s;
  Node a;
  Node b;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  const auto dht_config = [](Node& node, std::vector<std::string> query, bool participate) {
    AmpDhtProtocolConfig config;
    config.local_peer_id = node.host.LocalPeerId();
    config.listen_multiaddrs = {node.LoopbackMultiaddr()};
    config.current_listen_multiaddrs = [ma = node.LoopbackMultiaddr()]() { return std::vector<std::string>{ma}; };
    config.device_signing_secret = node.secret_key;
    config.device_signing_public = node.public_key;
    config.query_peer_keys = std::move(query);
    config.participate = participate;
    node.host.ConfigureAmpDht(std::move(config));
  };
  dht_config(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  dht_config(b, {s.host.LocalPeerId()}, true);
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  dht_config(a, {s.host.LocalPeerId()}, false);

  // B publishes itself at S (its DHT's tick, within its first gate check).
  const auto s_holds_b = [&]() {
    for (const PeerRoutingRecord& record : s.host.DhtNodes()) {
      if (record.peer_id == b.host.LocalPeerId()) {
        return true;
      }
    }
    return false;
  };
  for (int i = 0; i < 100 && !s_holds_b(); ++i) {
    std::this_thread::sleep_for(100ms);
  }
  ASSERT_TRUE(s_holds_b()) << "S holds B's record (DhtNodes)";

  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  ASSERT_FALSE(a.connectivity.Dial()->IsDialable(b.host.LocalPeerId())) << "A knows no address for B";

  MeshHopPolicy no_lookups;
  no_lookups.dht_peer_lookup = false;
  a.connectivity.SetHopPolicy(no_lookups);
  const auto unlooked = OpenAndWait(*port, b.host.LocalPeerId(), 10s);
  ASSERT_TRUE(unlooked.has_value());
  ASSERT_FALSE(*unlooked);
  EXPECT_EQ(unlooked->error().GetCode(), PortOpenErr::NoAddress) << unlooked->error().message;

  a.connectivity.SetHopPolicy(MeshHopPolicy{}); // lookups on (the default)
  const auto opened =
      OpenByClassAndWait(*port, b.host.LocalPeerId(), PeerReachRequest{}, pp::amp::ChannelClass::Control, 20s);
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_EQ(opened->value().kind, PeerLinkKind::Direct);
  EXPECT_TRUE(a.connectivity.Dial()->IsDialable(b.host.LocalPeerId())) << "B's address, registered from its record";
  EXPECT_EQ(served->WaitFor(1, 5s), 1u);

  auto session = opened->value().channel.session;
  a.host.RunOnLane([&session]() { session.reset(); });
}

// A host given its identity as a signer alone (no key bytes): the signer proves it in each handshake and signs its DHT
// record, which carries the public key, so a peer that knows no address for it looks it up and reaches it.
TEST_F(MeshPortTest, AHostWithASignerAloneHandshakesAndPublishesItsRecord) {
  auto served = std::make_shared<Served>();
  Node s;
  Node a;
  Node b;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.StartWithSigner());
  const auto dht_config = [](Node& node, std::vector<std::string> query, bool participate) {
    AmpDhtProtocolConfig config;
    config.local_peer_id = node.host.LocalPeerId();
    config.listen_multiaddrs = {node.LoopbackMultiaddr()};
    config.current_listen_multiaddrs = [ma = node.LoopbackMultiaddr()]() { return std::vector<std::string>{ma}; };
    config.query_peer_keys = std::move(query); // no device_signing_secret or _public: the host's signer signs
    config.participate = participate;
    node.host.ConfigureAmpDht(std::move(config));
  };
  dht_config(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  dht_config(b, {s.host.LocalPeerId()}, true);
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  dht_config(a, {s.host.LocalPeerId()}, false);

  const auto b_at_s = [&]() -> std::optional<PeerRoutingRecord> {
    for (const PeerRoutingRecord& record : s.host.DhtNodes()) {
      if (record.peer_id == b.host.LocalPeerId()) {
        return record;
      }
    }
    return std::nullopt;
  };
  for (int i = 0; i < 100 && !b_at_s(); ++i) {
    std::this_thread::sleep_for(100ms);
  }
  const auto record = b_at_s();
  ASSERT_TRUE(record.has_value()) << "S holds B's record";
  EXPECT_TRUE(VerifyPeerRoutingRecordStandalone(*record)) << "signed by B's signer, with B's public key";
  EXPECT_GE(b.record_signs.load(), 1);
  EXPECT_GE(b.identity_signs.load(), 1) << "B's link to S was proved by the signer";

  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  ASSERT_FALSE(a.connectivity.Dial()->IsDialable(b.host.LocalPeerId())) << "A knows no address for B";
  const auto opened =
      OpenByClassAndWait(*port, b.host.LocalPeerId(), PeerReachRequest{}, pp::amp::ChannelClass::Control, 20s);
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_EQ(opened->value().channel.peer_id, b.host.LocalPeerId());
  EXPECT_EQ(served->WaitFor(1, 5s), 1u);

  auto session = opened->value().channel.session;
  a.host.RunOnLane([&session]() { session.reset(); });
}

// HR005's order: the relays a peer names come before a lookup, and the lookup comes once, after what was given failed.
// A names a relay for B that answers nothing (a home node's relay gone): the open tries it, misses, looks B up once at
// S, finds B's address and goes direct.
TEST_F(MeshPortTest, AnOpenTriesNamedRelaysThenLooksThePeerUpOnce) {
  auto served = std::make_shared<Served>();
  Node s;
  Node a;
  Node b;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  const auto dht_config = [](Node& node, std::vector<std::string> query, bool participate) {
    AmpDhtProtocolConfig config;
    config.local_peer_id = node.host.LocalPeerId();
    config.listen_multiaddrs = {node.LoopbackMultiaddr()};
    config.current_listen_multiaddrs = [ma = node.LoopbackMultiaddr()]() { return std::vector<std::string>{ma}; };
    config.device_signing_secret = node.secret_key;
    config.device_signing_public = node.public_key;
    config.query_peer_keys = std::move(query);
    config.participate = participate;
    node.host.ConfigureAmpDht(std::move(config));
  };
  dht_config(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  dht_config(b, {s.host.LocalPeerId()}, true);
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  dht_config(a, {s.host.LocalPeerId()}, false);
  const auto s_holds_b = [&]() {
    for (const PeerRoutingRecord& record : s.host.DhtNodes()) {
      if (record.peer_id == b.host.LocalPeerId()) {
        return true;
      }
    }
    return false;
  };
  for (int i = 0; i < 100 && !s_holds_b(); ++i) {
    std::this_thread::sleep_for(100ms);
  }
  ASSERT_TRUE(s_holds_b());

  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  const std::string gone_relay = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP"; // no address anywhere
  const auto named_for_b = [&]() {
    std::vector<std::string> named;
    for (int i = 0; i < 50; ++i) { // registered by a post to the lane
      a.host.RunOnLane([&]() { named = a.connectivity.PeerRelaysOnLane(b.host.LocalPeerId()); });
      if (!named.empty()) {
        break;
      }
      std::this_thread::sleep_for(20ms);
    }
    return named;
  };
  a.connectivity.RegisterPeerRelays(b.host.LocalPeerId(), {gone_relay});
  EXPECT_EQ(named_for_b(), (std::vector<std::string>{gone_relay}));

  const auto opened =
      OpenByClassAndWait(*port, b.host.LocalPeerId(), PeerReachRequest{}, pp::amp::ChannelClass::Control, 60s);
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_EQ(opened->value().kind, PeerLinkKind::Direct);
  EXPECT_TRUE(a.connectivity.Dial()->IsDialable(b.host.LocalPeerId())) << "B's address, from the lookup after the miss";
  EXPECT_EQ(served->WaitFor(1, 5s), 1u);

  a.connectivity.RegisterPeerRelays(b.host.LocalPeerId(), {}); // none forgets them
  EXPECT_TRUE(named_for_b().empty());
  auto session = opened->value().channel.session;
  a.host.RunOnLane([&session]() { session.reset(); });
}

// Warm and LookUpPeer do the same lookup without an open: the address lands in the dial registry (the prefetch a
// product did itself before an invite).
TEST_F(MeshPortTest, WarmAndLookUpPeerRegisterAnAddressFromTheDht) {
  Node s;
  Node a;
  Node b;
  Node c;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  ASSERT_TRUE(c.Start());
  const auto dht_config = [](Node& node, std::vector<std::string> query, bool participate) {
    AmpDhtProtocolConfig config;
    config.local_peer_id = node.host.LocalPeerId();
    config.listen_multiaddrs = {node.LoopbackMultiaddr()};
    config.current_listen_multiaddrs = [ma = node.LoopbackMultiaddr()]() { return std::vector<std::string>{ma}; };
    config.device_signing_secret = node.secret_key;
    config.device_signing_public = node.public_key;
    config.query_peer_keys = std::move(query);
    config.participate = participate;
    node.host.ConfigureAmpDht(std::move(config));
  };
  dht_config(s, {}, true);
  for (Node* node : {&b, &c}) {
    ASSERT_TRUE(node->host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
    dht_config(*node, {s.host.LocalPeerId()}, true);
  }
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  dht_config(a, {s.host.LocalPeerId()}, false);
  const auto s_holds = [&](const std::string& peer) {
    for (const PeerRoutingRecord& record : s.host.DhtNodes()) {
      if (record.peer_id == peer) {
        return true;
      }
    }
    return false;
  };
  for (int i = 0; i < 100 && !(s_holds(b.host.LocalPeerId()) && s_holds(c.host.LocalPeerId())); ++i) {
    std::this_thread::sleep_for(100ms);
  }
  ASSERT_TRUE(s_holds(b.host.LocalPeerId()) && s_holds(c.host.LocalPeerId()));

  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  port->Warm(b.host.LocalPeerId());
  for (int i = 0; i < 100 && !a.connectivity.Dial()->IsDialable(b.host.LocalPeerId()); ++i) {
    std::this_thread::sleep_for(100ms);
  }
  EXPECT_TRUE(a.connectivity.Dial()->IsDialable(b.host.LocalPeerId())) << "Warm looked B up";

  auto found = std::make_shared<std::promise<bool>>();
  a.connectivity.LookUpPeer(c.host.LocalPeerId(), [found](bool known) { found->set_value(known); });
  auto known = found->get_future();
  ASSERT_EQ(known.wait_for(10s), std::future_status::ready);
  EXPECT_TRUE(known.get());
  EXPECT_TRUE(a.connectivity.Dial()->IsDialable(c.host.LocalPeerId()));

  auto missing = std::make_shared<std::promise<bool>>();
  a.connectivity.LookUpPeer("12D3KooWNobodyInTheDhtForTheMeshPortTest",
                            [missing](bool known) { missing->set_value(known); });
  auto none = missing->get_future();
  ASSERT_EQ(none.wait_for(20s), std::future_status::ready);
  EXPECT_FALSE(none.get());
  port->ClearWarm(b.host.LocalPeerId());
}

// A record with relays and no address (docs/DHT.md § 8.5, version 3), held by a server: LookUpPeer answers the peer
// known by the relays it names, and registers them. C stores such a record of its own at S by hand (nothing publishes
// one yet); A, whose query peer is S, looks C up.
TEST_F(MeshPortTest, LookUpPeerKnowsAPeerByTheRelaysItsRecordNamesAlone) {
  Node s;
  Node a;
  Node c;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(c.Start());
  const auto dht_config = [](Node& node, std::vector<std::string> query, bool participate) {
    AmpDhtProtocolConfig config;
    config.local_peer_id = node.host.LocalPeerId();
    config.listen_multiaddrs = {node.LoopbackMultiaddr()};
    config.current_listen_multiaddrs = [ma = node.LoopbackMultiaddr()]() { return std::vector<std::string>{ma}; };
    config.device_signing_secret = node.secret_key;
    config.device_signing_public = node.public_key;
    config.query_peer_keys = std::move(query);
    config.participate = participate;
    node.host.ConfigureAmpDht(std::move(config));
  };
  dht_config(s, {}, true);
  ASSERT_TRUE(c.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  dht_config(a, {s.host.LocalPeerId()}, false);

  PeerRoutingRecord record;
  record.peer_id = c.host.LocalPeerId();
  record.seq = 1;
  record.ttl_seconds = 3600;
  record.issued_at = static_cast<int64_t>(std::time(nullptr));
  SetPeerRoutingRecordRelays(record, {s.host.LocalPeerId()});
  auto signed_record = SignPeerRoutingRecord(record, c.secret_key);
  ASSERT_TRUE(static_cast<bool>(signed_record)) << signed_record.error().message;
  common::Object store;
  store.set("op", "store");
  store.set("req_id", "v3");
  store.set("version", int64_t{1});
  store.set("record", PeerRoutingRecordToObject(*signed_record));
  pp::amp::AmpStack* c_amp = MeshHostInternal::Amp(c.host);
  ASSERT_NE(c_amp, nullptr);
  const test::RawJsonReplies replies =
      test::RawJsonExchangeOnLane(c_amp->Runtime(), s.host.LocalPeerId(), kDhtProtocolId, {common::DumpJson(store)});
  ASSERT_EQ(replies.frames.size(), 1u) << "opened=" << replies.opened;
  EXPECT_NE(replies.frames[0].find("store_result"), std::string::npos) << replies.frames[0];

  auto found = std::make_shared<std::promise<bool>>();
  a.connectivity.LookUpPeer(c.host.LocalPeerId(), [found](bool known) { found->set_value(known); });
  auto known = found->get_future();
  ASSERT_EQ(known.wait_for(10s), std::future_status::ready);
  EXPECT_TRUE(known.get()) << "known by its relays";
  EXPECT_FALSE(a.connectivity.Dial()->IsDialable(c.host.LocalPeerId())) << "no address registered";
  std::vector<std::string> named;
  for (int i = 0; i < 50 && named.empty(); ++i) {
    a.host.RunOnLane([&]() { named = a.connectivity.PeerRelaysOnLane(c.host.LocalPeerId()); });
    if (named.empty()) {
      std::this_thread::sleep_for(20ms);
    }
  }
  EXPECT_EQ(named, std::vector<std::string>{s.host.LocalPeerId()});
}

// Every callback the mesh takes is answered exactly once (v11.4.1): a lookup still in flight when the wiring is
// invalidated answers false inside that edge (it was dropped, never told, before); one asked after it answers false by
// itself; neither is answered again when the lookup ends.
TEST_F(MeshPortTest, ALookupPendingWhenTheWiringIsInvalidatedAnswersFalseOnce) {
  Node quiet; // the DHT's one query peer: it takes no inbound association, so a lookup through it never ends by itself
  Node a;
  ASSERT_TRUE(quiet.Start());
  ASSERT_TRUE(a.Start());
  MeshHostInternal::Amp(quiet.host)->Runtime().SetAcceptInbound(false);
  ASSERT_TRUE(a.host.RegisterEndpoint(quiet.host.LocalPeerId(), quiet.LoopbackMultiaddr()));
  AmpDhtProtocolConfig config;
  config.local_peer_id = a.host.LocalPeerId();
  config.device_signing_secret = a.secret_key;
  config.device_signing_public = a.public_key;
  config.query_peer_keys = {quiet.host.LocalPeerId()};
  config.participate = false;
  a.host.ConfigureAmpDht(std::move(config));

  struct Answers {
    std::mutex mu;
    std::vector<bool> known;
    void Add(bool k) {
      std::lock_guard lock(mu);
      known.push_back(k);
    }
    std::vector<bool> Get() {
      std::lock_guard lock(mu);
      return known;
    }
  };
  auto pending = std::make_shared<Answers>();
  a.connectivity.LookUpPeer("12D3KooWNobodyInTheDhtForTheLookUpTest", [pending](bool k) { pending->Add(k); });
  std::this_thread::sleep_for(500ms);
  ASSERT_TRUE(pending->Get().empty()) << "in flight: the query peer does not answer";
  a.connectivity.InvalidateAsyncOps(); // the mesh is about to stop
  EXPECT_EQ(pending->Get(), std::vector<bool>{false}) << "answered inside the edge";

  auto after = std::make_shared<Answers>();
  a.connectivity.LookUpPeer("12D3KooWNobodyInTheDhtForTheLookUpTest", [after](bool k) { after->Add(k); });
  for (int i = 0; i < 100 && after->Get().empty(); ++i) {
    std::this_thread::sleep_for(10ms);
  }
  EXPECT_EQ(after->Get(), std::vector<bool>{false}) << "unwired by then: no address learned";

  a.Stop(); // the rest of the product's order: the DHT stops, its lookup ends
  EXPECT_EQ(pending->Get(), std::vector<bool>{false}) << "never answered twice";
  EXPECT_EQ(after->Get(), std::vector<bool>{false});
}

/** The lookup answers of LookUpPeerFound, kept for the test's thread. */
struct FoundAnswers {
  std::mutex mu;
  std::condition_variable cv;
  std::vector<MeshConnectivity::PeerLookUp> found;

  std::function<void(MeshConnectivity::PeerLookUp)> Fn() {
    return [this](MeshConnectivity::PeerLookUp answer) {
      std::lock_guard lock(mu);
      found.push_back(std::move(answer));
      cv.notify_all();
    };
  }
  std::optional<MeshConnectivity::PeerLookUp> Wait(std::chrono::milliseconds within) {
    std::unique_lock lock(mu);
    if (!cv.wait_for(lock, within, [&] { return !found.empty(); })) {
      return std::nullopt;
    }
    return found.front();
  }
  size_t Count() {
    std::lock_guard lock(mu);
    return found.size();
  }
};

/** `node`'s DHT as the tests here make it (its loopback address, its keys), tuned by `tune`. */
void ConfigureDht(Node& node, std::vector<std::string> query, const bool participate,
                  const std::function<void(AmpDhtProtocolConfig&)>& tune = {}) {
  AmpDhtProtocolConfig config;
  config.local_peer_id = node.host.LocalPeerId();
  config.listen_multiaddrs = {node.LoopbackMultiaddr()};
  config.current_listen_multiaddrs = [ma = node.LoopbackMultiaddr()]() { return std::vector<std::string>{ma}; };
  config.device_signing_secret = node.secret_key;
  config.device_signing_public = node.public_key;
  config.query_peer_keys = std::move(query);
  config.participate = participate;
  if (tune) {
    tune(config);
  }
  node.host.ConfigureAmpDht(std::move(config));
}

/** Wait until `server`'s store holds `peer`'s record (published by the peer's DHT tick). */
bool WaitHeld(Node& server, const std::string& peer) {
  for (int i = 0; i < 100; ++i) {
    for (const PeerRoutingRecord& record : server.host.DhtNodes()) {
      if (record.peer_id == peer) {
        return true;
      }
    }
    std::this_thread::sleep_for(100ms);
  }
  return false;
}

// docs/DHT.md § 8.4: a lookup the DHT refuses here (its lookups in flight at their cap) is not looked at, never a miss
// of the peer. LookUpPeerFound says so; an open whose lookup before the reach was refused still asks after its miss
// (refused again here: the failure says the DHT did not look); nothing is kept against the peer, so once the cap has
// room the next open looks it up and reaches it.
TEST_F(MeshPortTest, ALookupRefusedAtTheCapIsNotLookedAtAndTheNextOpenAsksAgain) {
  auto served = std::make_shared<Served>();
  Node s;
  Node quiet; // a query peer that takes no inbound association: a lookup that asks it waits for it
  Node a;
  Node b;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(quiet.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  MeshHostInternal::Amp(quiet.host)->Runtime().SetAcceptInbound(false);
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(b, {s.host.LocalPeerId()}, true);
  ASSERT_TRUE(WaitHeld(s, b.host.LocalPeerId()));
  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));

  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ASSERT_TRUE(a.host.RegisterEndpoint(quiet.host.LocalPeerId(), quiet.LoopbackMultiaddr()));
  ConfigureDht(a, {s.host.LocalPeerId(), quiet.host.LocalPeerId()}, false,
               [](AmpDhtProtocolConfig& config) { config.tunables.max_concurrent_lookups = 1; });
  // The cap's one lookup, held by the quiet query peer.
  FoundAnswers holder;
  a.connectivity.LookUpPeerFound("12D3KooWNobodyInTheDhtHoldsTheCapForTheTest", holder.Fn());
  std::this_thread::sleep_for(300ms);
  ASSERT_EQ(holder.Count(), 0u) << "in flight: the quiet query peer does not answer";
  const auto holder_asked = std::chrono::steady_clock::now();

  FoundAnswers refused;
  a.connectivity.LookUpPeerFound(b.host.LocalPeerId(), refused.Fn());
  const auto refusal = refused.Wait(5s);
  ASSERT_TRUE(refusal.has_value());
  EXPECT_FALSE(refusal->known);
  EXPECT_TRUE(refusal->not_looked);
  EXPECT_TRUE(refusal->helper.empty());

  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  for (const MeshDhtLookup mode : {MeshDhtLookup::Early, MeshDhtLookup::AfterMiss}) {
    MeshHopPolicy policy;
    policy.dht_lookup = mode;
    a.connectivity.SetHopPolicy(policy);
    const auto unlooked = OpenAndWait(*port, b.host.LocalPeerId(), 10s);
    ASSERT_TRUE(unlooked.has_value());
    ASSERT_FALSE(*unlooked);
    EXPECT_EQ(unlooked->error().GetCode(), PortOpenErr::NoAddress) << unlooked->error().message;
    EXPECT_NE(unlooked->error().message.find("the DHT did not look"), std::string::npos)
        << "asked after the miss, and refused again: " << unlooked->error().message;
  }
  ASSERT_EQ(holder.Count(), 0u) << "the cap was full throughout";

  // The quiet query peer's lookup ends (its link is never made); the cap has room again.
  const auto held = holder.Wait(60s);
  ASSERT_TRUE(held.has_value());
  EXPECT_FALSE(held->known);
  EXPECT_FALSE(held->not_looked);
  std::printf("the holder's lookup took %lld ms\n",
              static_cast<long long>(
                  std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - holder_asked)
                      .count()));
  a.connectivity.SetHopPolicy(MeshHopPolicy{});
  const auto opened = OpenAndWait(*port, b.host.LocalPeerId(), 30s);
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_TRUE(a.connectivity.Dial()->IsDialable(b.host.LocalPeerId())) << "looked up: nothing was kept against B";
  EXPECT_EQ(served->WaitFor(1, 5s), 1u);
  auto session = opened->value().channel.session;
  a.host.RunOnLane([&session]() { session.reset(); });
}

// `AfterMiss` (docs/DHT.md § 8.4): no lookup before the open nor in Warm; a peer with nothing to try is a miss at once,
// so the open looks it up then and reaches it. `Off` never looks, and neither does a `dht_peer_lookup` of false.
TEST_F(MeshPortTest, AfterMissLooksAPeerUpOnlyOnceAReachToItMissed) {
  auto served = std::make_shared<Served>();
  Node s;
  Node a;
  Node b;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(b, {s.host.LocalPeerId()}, true);
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(a, {s.host.LocalPeerId()}, false);
  ASSERT_TRUE(WaitHeld(s, b.host.LocalPeerId()));
  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);

  MeshHopPolicy off;
  off.dht_lookup = MeshDhtLookup::Off;
  MeshHopPolicy switched_off; // the older switch: false is Off whatever dht_lookup says
  switched_off.dht_peer_lookup = false;
  switched_off.dht_lookup = MeshDhtLookup::AfterMiss;
  for (const MeshHopPolicy& never : {off, switched_off}) {
    a.connectivity.SetHopPolicy(never);
    const auto unlooked = OpenAndWait(*port, b.host.LocalPeerId(), 10s);
    ASSERT_TRUE(unlooked.has_value());
    ASSERT_FALSE(*unlooked);
    EXPECT_EQ(unlooked->error().GetCode(), PortOpenErr::NoAddress) << unlooked->error().message;
    EXPECT_EQ(unlooked->error().message.find("the DHT did not look"), std::string::npos);
  }

  MeshHopPolicy after_miss;
  after_miss.dht_lookup = MeshDhtLookup::AfterMiss;
  a.connectivity.SetHopPolicy(after_miss);
  port->Warm(b.host.LocalPeerId());
  std::this_thread::sleep_for(1500ms); // a lookup of B at S answers within a few ms here
  EXPECT_FALSE(a.connectivity.Dial()->IsDialable(b.host.LocalPeerId())) << "Warm does not look up under AfterMiss";
  port->ClearWarm(b.host.LocalPeerId());

  const auto opened = OpenAndWait(*port, b.host.LocalPeerId(), 20s);
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_EQ(opened->value().kind, PeerLinkKind::Direct);
  EXPECT_TRUE(a.connectivity.Dial()->IsDialable(b.host.LocalPeerId())) << "B's address, from the lookup after the miss";
  EXPECT_EQ(served->WaitFor(1, 5s), 1u);
  auto session = opened->value().channel.session;
  a.host.RunOnLane([&session]() { session.reset(); });
}

// After a miss, the lookup looks up no peer outside the audience: one the audience leaves out (a contact not marked
// Friendly, under Friendly), one the published policy does not know, and any while nothing is published.
TEST_F(MeshPortTest, AfterAMissAPeerOutsideTheAudienceIsNotLookedUp) {
  Node s;
  Node a;
  Node b;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(b, {s.host.LocalPeerId()}, true);
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(a, {s.host.LocalPeerId()}, false);
  ASSERT_TRUE(WaitHeld(s, b.host.LocalPeerId()));
  MeshHopPolicy after_miss;
  after_miss.dht_lookup = MeshDhtLookup::AfterMiss;
  a.connectivity.SetHopPolicy(after_miss);
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  const std::string peer = b.host.LocalPeerId();

  AddressDisclosurePolicy not_friendly;
  not_friendly.audience = DirectAudience::Friendly;
  not_friendly.contacts.insert(peer);
  AddressDisclosurePolicy unknown; // contacts only, and B is none
  const std::vector<std::pair<const char*, std::optional<AddressDisclosurePolicy>>> cases = {
      {"a contact not marked Friendly", not_friendly},
      {"a peer the policy does not know", unknown},
      {"nothing published", std::nullopt}};
  for (const auto& [name, policy] : cases) {
    AddressDisclosureGate gate;
    if (policy) {
      gate.Publish(*policy);
    }
    a.host.SetAddressDisclosure(&gate);
    const auto opened = OpenAndWait(*port, peer, 20s);
    ASSERT_TRUE(opened.has_value()) << name;
    EXPECT_FALSE(*opened) << name << ": no relay here, so the circuit is the only way";
    std::this_thread::sleep_for(1500ms); // a lookup of B at S answers within a few ms here
    EXPECT_FALSE(a.connectivity.Dial()->IsDialable(peer)) << name << ": B was looked up after the miss";
    a.host.SetAddressDisclosure(nullptr);
  }
}

// docs/DHT.md § 4.4: after a reach to what the host holds missed, the lookup looks past it. B went and nothing newer is
// published: the open fails saying so, after one walk; a second open inside the minute walks no more (its lookup
// before the reach is answered by the held record, and the one after its miss by the same "nothing newer").
TEST_F(MeshPortTest, AnOpenToAPeerThatWentWalksOnceAfterItsMissAndNotAgainInTheMinute) {
  auto served = std::make_shared<Served>();
  Node s;
  Node a;
  Node b;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(b, {s.host.LocalPeerId()}, true);
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(a, {s.host.LocalPeerId()}, false);
  ASSERT_TRUE(WaitHeld(s, b.host.LocalPeerId()));
  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  const std::string peer = b.host.LocalPeerId();

  const auto opened = OpenAndWait(*port, peer, 20s);
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  auto session = opened->value().channel.session;
  a.host.RunOnLane([&session]() { session.reset(); });
  b.Stop();
  // An open while A still holds a link to B rides the dying link and fails before it reaches the miss.
  for (int i = 0; i < 100 && port->IsReachable(peer); ++i) {
    std::this_thread::sleep_for(50ms);
  }
  ASSERT_FALSE(port->IsReachable(peer)) << "A's links to B close when B stops";

  const DhtOpsStats before = MeshHostInternal::AmpDht(a.host)->Stats();
  const auto missed = OpenAndWait(*port, peer, 30s); // its reach gives up after its dials time out (~16 s)
  ASSERT_TRUE(missed.has_value());
  ASSERT_FALSE(*missed);
  EXPECT_NE(missed->error().message.find("(the DHT holds nothing newer)"), std::string::npos)
      << missed->error().message;
  const DhtOpsStats after_one = MeshHostInternal::AmpDht(a.host)->Stats();
  const auto first_answered = std::chrono::steady_clock::now();
  EXPECT_EQ(after_one.find_peer_issued, before.find_peer_issued + 1) << "one walk: the one after the miss";
  EXPECT_EQ(after_one.after_miss_lookups, before.after_miss_lookups + 1);
  EXPECT_EQ(after_one.after_miss_nothing_newer, before.after_miss_nothing_newer + 1);

  const auto again = OpenAndWait(*port, peer, 30s);
  ASSERT_TRUE(again.has_value());
  ASSERT_FALSE(*again);
  EXPECT_NE(again->error().message.find("(the DHT holds nothing newer)"), std::string::npos) << again->error().message;
  const DhtOpsStats after_two = MeshHostInternal::AmpDht(a.host)->Stats();
  ASSERT_LT(std::chrono::steady_clock::now() - first_answered, 50s) << "the second open's miss must fall in the minute";
  EXPECT_EQ(after_two.find_peer_issued, after_one.find_peer_issued) << "inside the minute: no walk";
  EXPECT_EQ(after_two.after_miss_lookups, after_one.after_miss_lookups);
  EXPECT_EQ(after_two.after_miss_nothing_newer, after_one.after_miss_nothing_newer + 1);
}

// The record a host holds is what a reach failed at only if a lookup registered it (docs/DHT.md § 4.4): one the DHT
// found on its own, never dialled, is dialled after the miss, with no walk.
TEST_F(MeshPortTest, AfterAMissARecordHeldButNeverDialledIsDialledWithNoWalk) {
  auto served = std::make_shared<Served>();
  Node s;
  Node a;
  Node b;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(b, {s.host.LocalPeerId()}, true);
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(a, {s.host.LocalPeerId()}, false);
  ASSERT_TRUE(WaitHeld(s, b.host.LocalPeerId()));
  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));
  const std::string peer = b.host.LocalPeerId();

  // A's DHT holds B's record (its own lookup, not a port's: nothing registered), and A's dial book an old address.
  AmpDhtProtocol* dht = MeshHostInternal::AmpDht(a.host);
  ASSERT_NE(dht, nullptr);
  std::promise<bool> held;
  dht->FindPeer(peer, [&held](const AmpDhtProtocol::FindPeerRoe& found) { held.set_value(static_cast<bool>(found)); });
  ASSERT_TRUE(held.get_future().get());
  ASSERT_TRUE(a.connectivity.Dial()->RegisterEndpoint(peer, "/ip4/127.0.0.1/udp/9/adp/2/p2p/" + peer));

  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  const DhtOpsStats before = dht->Stats();
  const auto opened = OpenAndWait(*port, peer, 40s); // the old address's dials time out (~16 s), then the held one
  ASSERT_TRUE(opened.has_value());
  EXPECT_TRUE(*opened) << opened->error().message;
  const DhtOpsStats after = dht->Stats();
  EXPECT_EQ(after.find_peer_issued, before.find_peer_issued) << "no walk past a record never dialled";
  EXPECT_EQ(after.after_miss_lookups, before.after_miss_lookups);
}

/**
 * `subject` STOREs a record of its own at `server` by hand: `seq`, issued now, for `ttl_seconds`, at `addrs`, naming
 * `relays` (none: no relays entry).
 */
std::optional<PeerRoutingRecord> StoreOwnRecord(Node& subject, Node& server, const int64_t seq,
                                                const int64_t ttl_seconds, std::vector<std::string> addrs,
                                                const std::vector<std::string>& relays = {}) {
  PeerRoutingRecord record;
  record.peer_id = subject.host.LocalPeerId();
  record.seq = seq;
  record.ttl_seconds = ttl_seconds;
  record.issued_at = static_cast<int64_t>(std::time(nullptr));
  record.multiaddrs = std::move(addrs);
  SetPeerRoutingRecordRelays(record, relays);
  auto signed_record = SignPeerRoutingRecord(record, subject.secret_key);
  pp::amp::AmpStack* amp = MeshHostInternal::Amp(subject.host);
  if (!signed_record || !amp) {
    return std::nullopt;
  }
  common::Object store;
  store.set("op", "store");
  store.set("req_id", "own-" + std::to_string(seq));
  store.set("version", int64_t{1});
  store.set("record", PeerRoutingRecordToObject(*signed_record));
  // A channel that did not open is asked again: the link idles out between stores, and the server's own dial to the
  // subject (its table's ping) can meet the subject's, which drops one of the two.
  for (int attempt = 0; attempt < 3; ++attempt) {
    const test::RawJsonReplies replies = test::RawJsonExchangeOnLane(amp->Runtime(), server.host.LocalPeerId(),
                                                                     kDhtProtocolId, {common::DumpJson(store)});
    if (replies.opened) {
      if (replies.frames.size() != 1 || replies.frames[0].find("store_result") == std::string::npos) {
        return std::nullopt;
      }
      return *signed_record;
    }
  }
  return std::nullopt;
}

/** Wait until `dht` holds no live record for `peer` (the one it held expired). */
bool WaitNothingHeld(const AmpDhtProtocol& dht, const std::string& peer) {
  for (int i = 0; i < 150; ++i) {
    if (!dht.LocalRecord(peer)) {
      return true;
    }
    std::this_thread::sleep_for(100ms);
  }
  return false;
}

/** A lookup of the DHT's own (not a port's: it registers nothing); true when it found a record. */
bool DhtFinds(AmpDhtProtocol& dht, const std::string& peer) {
  auto found = std::make_shared<std::promise<bool>>();
  dht.FindPeer(peer, [found](const AmpDhtProtocol::FindPeerRoe& roe) { found->set_value(static_cast<bool>(roe)); });
  auto answer = found->get_future();
  return answer.wait_for(10s) == std::future_status::ready && answer.get();
}

// The record a lookup registered is the one a reach failed at, and no other (docs/DHT.md § 4.4). B's record at a high
// seq, at an address nobody answers, is registered and expires; B's record at a lower seq, at its address, comes to be
// held by a walk of the DHT's own. The open's reach misses at the old address, and the record held is dialled after
// the miss, with no walk: it was never registered, though a higher seq was.
TEST_F(MeshPortTest, AfterAMissALowerRecordHeldOnceTheRegisteredOneExpiredIsDialledWithNoWalk) {
  auto served = std::make_shared<Served>();
  Node s;
  Node a;
  Node b;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(a, {s.host.LocalPeerId()}, false);
  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));
  const std::string peer = b.host.LocalPeerId();
  AmpDhtProtocol* dht = MeshHostInternal::AmpDht(a.host);
  ASSERT_NE(dht, nullptr);

  // Seq 2000, for 5 s, at an address nobody answers: a port's lookup registers it.
  ASSERT_TRUE(StoreOwnRecord(b, s, 2000, 5, {"/ip4/127.0.0.1/udp/9/adp/2/p2p/" + peer}));
  FoundAnswers registered;
  a.connectivity.LookUpPeerFound(peer, registered.Fn());
  const auto first = registered.Wait(10s);
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(first->known);
  ASSERT_TRUE(WaitNothingHeld(*dht, peer)) << "seq 2000 expires";

  // Seq 1000, at B's address: S takes it (the higher one expired), and A's DHT finds it on its own.
  ASSERT_TRUE(StoreOwnRecord(b, s, 1000, 3600, {b.LoopbackMultiaddr()}));
  ASSERT_TRUE(DhtFinds(*dht, peer));
  ASSERT_EQ(dht->LocalRecord(peer).value_or(PeerRoutingRecord{}).seq, 1000);

  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  const DhtOpsStats before = dht->Stats();
  const auto opened = OpenAndWait(*port, peer, 40s); // the old address's dials time out (~16 s), then the held one
  ASSERT_TRUE(opened.has_value());
  EXPECT_TRUE(*opened) << opened->error().message;
  const DhtOpsStats after = dht->Stats();
  EXPECT_EQ(after.find_peer_issued, before.find_peer_issued) << "no walk past a record never dialled";
  EXPECT_EQ(after.after_miss_lookups, before.after_miss_lookups);
  if (*opened) {
    EXPECT_EQ(served->WaitFor(1, 5s), 1u);
    auto session = opened->value().channel.session;
    a.host.RunOnLane([&session]() { session.reset(); });
  }
}

// A lookup after a miss reads the record held as dialled only when it is the record a lookup registered last, by its
// seq and its issue time (docs/DHT.md § 4.4): a higher one registered later takes its place, and a record held at a
// lower seq, or at the same seq issued at another time, was never dialled. B stores its records at S by hand; A only
// looks B up, so A never links to B and each lookup after a miss answers what the rule says.
TEST_F(MeshPortTest, AfterAMissOnlyTheRecordALookupRegisteredLastReadsAsDialled) {
  Node s;
  Node a;
  Node b;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(a, {s.host.LocalPeerId()}, false);
  const std::string peer = b.host.LocalPeerId();
  const auto at = [&peer](const int port) {
    return "/ip4/127.0.0.1/udp/" + std::to_string(port) + "/adp/2/p2p/" + peer;
  };
  AmpDhtProtocol* dht = MeshHostInternal::AmpDht(a.host);
  ASSERT_NE(dht, nullptr);
  const auto after_miss = [&a, &peer]() {
    auto answers = std::make_shared<FoundAnswers>();
    a.connectivity.LookUpPeerAfterMiss(
        peer, [answers](MeshConnectivity::PeerLookUp found) { answers->Fn()(std::move(found)); });
    return answers->Wait(10s);
  };
  // Dialled with no walk: known, and the DHT issued no lookup. Read as dialled: nothing newer.
  const auto dialled_with_no_walk = [dht, &after_miss](const char* what) {
    const uint64_t walks = dht->Stats().find_peer_issued;
    const auto found = after_miss();
    ASSERT_TRUE(found.has_value()) << what;
    EXPECT_TRUE(found->known) << what;
    EXPECT_FALSE(found->nothing_newer) << what;
    EXPECT_EQ(dht->Stats().find_peer_issued, walks) << what;
  };
  const auto read_as_dialled = [&after_miss](const char* what) {
    const auto found = after_miss();
    ASSERT_TRUE(found.has_value()) << what;
    EXPECT_FALSE(found->known) << what;
    EXPECT_TRUE(found->nothing_newer) << what;
  };

  // Nothing held: the lookup walks and registers seq 1000.
  ASSERT_TRUE(StoreOwnRecord(b, s, 1000, 3600, {at(9)}));
  const auto walked = after_miss();
  ASSERT_TRUE(walked.has_value());
  ASSERT_TRUE(walked->known);

  // Seq 1000 reads as dialled: the lookup walks past it, finds seq 3000, and registers that in its place.
  ASSERT_TRUE(StoreOwnRecord(b, s, 3000, 5, {at(19)}));
  const uint64_t walks_before = dht->Stats().find_peer_issued;
  const auto newer = after_miss();
  ASSERT_TRUE(newer.has_value());
  ASSERT_TRUE(newer->known);
  EXPECT_EQ(dht->Stats().find_peer_issued, walks_before + 1) << "a walk past seq 1000";
  ASSERT_EQ(dht->LocalRecord(peer).value_or(PeerRoutingRecord{}).seq, 3000);
  read_as_dialled("seq 3000, registered after seq 1000");

  // Seq 3000 expires; seq 2000 comes to be held by a walk of the DHT's own: below what was registered, never dialled.
  ASSERT_TRUE(WaitNothingHeld(*dht, peer));
  ASSERT_TRUE(StoreOwnRecord(b, s, 2000, 5, {at(29)}));
  ASSERT_TRUE(DhtFinds(*dht, peer));
  dialled_with_no_walk("seq 2000, held below seq 3000 registered");
  read_as_dialled("seq 2000, registered");

  // Seq 2000 expires; seq 2000 again, issued later, comes to be held the same way: another record, never dialled.
  ASSERT_TRUE(WaitNothingHeld(*dht, peer));
  const auto again = StoreOwnRecord(b, s, 2000, 3600, {at(39)});
  ASSERT_TRUE(again.has_value());
  ASSERT_TRUE(DhtFinds(*dht, peer));
  ASSERT_EQ(dht->LocalRecord(peer).value_or(PeerRoutingRecord{}).issued_at, again->issued_at);
  dialled_with_no_walk("seq 2000 issued later");
  read_as_dialled("seq 2000 issued later, registered");
}

// A found peer whose key the dial book let go (full: Amp keeps its keys to the links, the dials and a room past them):
// the record a lookup registered last is held, but no dial went to it. The open's miss says the key was out of the book
// (`relay_named`: the reach's dials, PeerReachCoordinator::DialsSeen; else the open found nothing to try), and the
// lookup after it registers the record again, with no walk, and the next reach connects.
void ReachAFoundPeerWhoseKeyTheDialBookLetGo(const bool relay_named) {
  auto served = std::make_shared<Served>();
  Node s;
  Node a;
  Node b;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(a, {s.host.LocalPeerId()}, false);
  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));
  const std::string peer = b.host.LocalPeerId();
  AmpDhtProtocol* dht = MeshHostInternal::AmpDht(a.host);
  ASSERT_NE(dht, nullptr);
  IDialRegistry* book = a.connectivity.Dial();
  ASSERT_NE(book, nullptr);
  const auto wait_dialable = [book, &peer](const bool dialable) {
    for (int i = 0; i < 500 && book->IsDialable(peer) != dialable; ++i) {
      std::this_thread::sleep_for(10ms);
    }
    return book->IsDialable(peer) == dialable;
  };

  // A lookup registers B's record, at B's address.
  ASSERT_TRUE(StoreOwnRecord(b, s, 1000, 3600, {b.LoopbackMultiaddr()}));
  FoundAnswers registered;
  a.connectivity.LookUpPeerFound(peer, registered.Fn());
  const auto found = registered.Wait(10s);
  ASSERT_TRUE(found.has_value());
  ASSERT_TRUE(found->known);
  ASSERT_TRUE(wait_dialable(true));

  // As many keys as the book keeps, registered after B's and unproved as B's is: B's, used least, goes first.
  const pp::amp::PeerLinkConfig links = MakeMeshLinkConfig(a.host.Limits());
  const size_t keys = links.max_links + 2 * links.max_concurrent_dials + links.dial_book_room;
  for (size_t i = 0; i < keys; ++i) {
    const std::string key = "fill-" + std::to_string(i);
    const std::string ip = "/ip4/10.77." + std::to_string(i / 250) + "." + std::to_string(i % 250 + 1);
    ASSERT_TRUE(book->RegisterUnprovenEndpoints(key, {ip + "/udp/9/adp/2/p2p/" + key}));
  }
  ASSERT_TRUE(wait_dialable(false)) << "B's key let go";
  ASSERT_EQ(dht->LocalRecord(peer).value_or(PeerRoutingRecord{}).seq, 1000) << "its record still held";

  if (relay_named) {
    a.connectivity.RegisterPeerRelays(peer, {"QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP"}); // no address anywhere
  } else {
    MeshHopPolicy policy; // no lookup before the reach: the open finds nothing to try
    policy.dht_lookup = MeshDhtLookup::AfterMiss;
    a.connectivity.SetHopPolicy(policy);
  }
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  const DhtOpsStats before = dht->Stats();
  const auto opened = OpenByClassAndWait(*port, peer, PeerReachRequest{}, pp::amp::ChannelClass::Control, 60s);
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_EQ(opened->value().kind, PeerLinkKind::Direct);
  EXPECT_EQ(dht->Stats().after_miss_lookups, before.after_miss_lookups) << "registered again, with no walk";
  EXPECT_EQ(served->WaitFor(1, 5s), 1u);
  auto session = opened->value().channel.session;
  a.host.RunOnLane([&session]() { session.reset(); });
}

// The peer names a relay nothing reaches, so the open asks the DHT only after its reach missed.
TEST_F(MeshPortTest, AFoundPeerWhoseKeyTheDialBookLetGoIsRegisteredAgainAfterAMiss) {
  ReachAFoundPeerWhoseKeyTheDialBookLetGo(/*relay_named=*/true);
}

// No relay and no lookup before the reach: the open finds nothing to try, a miss already, and the lookup after it reads
// that as the key out of the book.
TEST_F(MeshPortTest, AFoundPeerWhoseKeyTheDialBookLetGoIsRegisteredAgainWhenTheOpenFindsNothingToTry) {
  ReachAFoundPeerWhoseKeyTheDialBookLetGo(/*relay_named=*/false);
}

// A dial Amp refuses for a key its book let go (EndpointNotRegistered) tells no link event: no failed dial, no attempt.
// The lookup after a miss rests on that (DialsSeen::none_booked): a failed dial would start the lookup beside the
// reach (WatchDialMiss) with no word of the reach's, and spend the open's one lookup before the reach's fact is known.
TEST_F(MeshPortTest, ADialRefusedForAKeyTheBookLetGoTellsNoLinkEvent) {
  struct Events {
    std::mutex mu;
    std::vector<pp::amp::LinkEvent> list;
  };
  auto events = std::make_shared<Events>(); // the listener lives as long as A's Amp stack
  Node a;
  Node b;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  const std::string peer = b.host.LocalPeerId();
  IDialRegistry* book = a.connectivity.Dial();
  ASSERT_NE(book, nullptr);
  const auto wait_for = [](const std::function<bool()>& done) {
    for (int i = 0; i < 500 && !done(); ++i) {
      std::this_thread::sleep_for(10ms);
    }
    return done();
  };
  a.host.RunOnLane([&a, events, peer]() {
    (void)MeshHostInternal::Amp(a.host)->Runtime().AddLinkEventListener([events, peer](const pp::amp::LinkEvent& e) {
      if (e.dial_key == peer || e.peer_id == peer) {
        std::lock_guard lock(events->mu);
        events->list.push_back(e);
      }
    });
  });

  // B at its address, proved (a link's word), then as many keys as the book keeps after it: B's, used least, goes.
  ASSERT_TRUE(book->RegisterEndpoints(peer, {b.LoopbackMultiaddr()}));
  ASSERT_TRUE(wait_for([&] { return book->IsDialable(peer); }));
  const pp::amp::PeerLinkConfig links = MakeMeshLinkConfig(a.host.Limits());
  const size_t keys = links.max_links + 2 * links.max_concurrent_dials + links.dial_book_room;
  for (size_t i = 0; i < keys; ++i) {
    const std::string key = "fill-" + std::to_string(i);
    const std::string ip = "/ip4/10.77." + std::to_string(i / 250) + "." + std::to_string(i % 250 + 1);
    ASSERT_TRUE(book->RegisterEndpoints(key, {ip + "/udp/9/adp/2/p2p/" + key}));
  }
  ASSERT_TRUE(wait_for([&] { return !book->IsDialable(peer); })) << "B's key let go";

  auto answered = std::make_shared<std::promise<pp::amp::LinkRoe>>();
  auto dial = answered->get_future();
  test::EnsureAssociation(a.host, peer, [answered](pp::amp::LinkRoe r) { answered->set_value(std::move(r)); });
  ASSERT_EQ(dial.wait_for(10s), std::future_status::ready);
  const pp::amp::LinkRoe refused = dial.get();
  ASSERT_FALSE(refused);
  EXPECT_EQ(refused.error().GetCode(), pp::amp::LinkErr::EndpointNotRegistered) << refused.error().message;
  // Amp tells link events off the dial's stack, at its next turns: any the refusal told is in by then.
  std::this_thread::sleep_for(500ms);
  a.host.RunOnLane([] {});
  {
    std::lock_guard lock(events->mu);
    EXPECT_TRUE(events->list.empty()) << "told " << events->list.size() << " link event(s) for the refused dial";
  }
  const PeerReachFacts facts = a.connectivity.ReachFacts(peer);
  EXPECT_TRUE(facts.dial_failed_at.empty());
  EXPECT_TRUE(facts.dial_tried.empty());
}

// A record held that no lookup registered is dialled with no walk, unless every way it names is one the reach record
// holds down (docs/DHT.md § 4.4): then the reach failed at it all the same, and the lookup after the miss looks past
// it. One way not held down is enough to dial it. A record naming relays alone counts its relays. B stores its records
// at S by hand; A only looks B up, and its DHT reads a reach record of the test's own.
TEST_F(MeshPortTest, AfterAMissARecordHeldWhoseEveryWayIsHeldDownIsLookedPast) {
  Node s;
  Node a;
  Node b;
  Node c; // a relay B names, never dialled here
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  ASSERT_TRUE(c.Start());
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  auto marks = std::make_shared<PeerReachRecord>();
  ConfigureDht(a, {s.host.LocalPeerId()}, false, [marks](AmpDhtProtocolConfig& config) {
    WireDhtReach(config, [marks](const std::string& peer_id) { return marks->Facts(peer_id, 0); });
  });
  const std::string peer = b.host.LocalPeerId();
  const std::string relay = c.host.LocalPeerId();
  const auto at = [&peer](const int port) {
    return "/ip4/127.0.0.1/udp/" + std::to_string(port) + "/adp/2/p2p/" + peer;
  };
  const auto hold = [&marks](const std::string& id, std::vector<std::string> failed_at) {
    marks->NoteFailed(id, PeerReachFailure::NoAnswer, PeerReachRecord::NowMs(), 0, std::move(failed_at));
  };
  AmpDhtProtocol* dht = MeshHostInternal::AmpDht(a.host);
  ASSERT_NE(dht, nullptr);
  const auto after_miss = [&a, &peer]() {
    auto answers = std::make_shared<FoundAnswers>();
    a.connectivity.LookUpPeerAfterMiss(
        peer, [answers](MeshConnectivity::PeerLookUp found) { answers->Fn()(std::move(found)); });
    return answers->Wait(10s);
  };
  // Each record lives 5 s: the one held expires, then the next comes to be held by a walk of the DHT's own (a lookup
  // answers from a record held, and registers nothing here).
  const auto comes_to_be_held = [&](const int64_t seq, std::vector<std::string> addrs,
                                    const std::vector<std::string>& relays = {}) {
    ASSERT_TRUE(WaitNothingHeld(*dht, peer));
    ASSERT_TRUE(StoreOwnRecord(b, s, seq, 5, std::move(addrs), relays));
    ASSERT_TRUE(DhtFinds(*dht, peer));
    ASSERT_EQ(dht->LocalRecord(peer).value_or(PeerRoutingRecord{}).seq, seq);
  };

  // A lookup before any miss registers seq 1000.
  ASSERT_TRUE(StoreOwnRecord(b, s, 1000, 5, {at(9)}));
  FoundAnswers registered;
  a.connectivity.LookUpPeerFound(peer, registered.Fn());
  const auto first = registered.Wait(10s);
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(first->known);

  // Seq 2000 at two addresses, B held down at one of them: the other is a way, so it is dialled with no walk.
  comes_to_be_held(2000, {at(19), at(29)});
  hold(peer, {at(19)});
  const DhtOpsStats before_way = dht->Stats();
  const auto with_a_way = after_miss();
  ASSERT_TRUE(with_a_way.has_value());
  EXPECT_TRUE(with_a_way->known) << "one way not held down";
  EXPECT_FALSE(with_a_way->nothing_newer);
  EXPECT_EQ(dht->Stats().after_miss_lookups, before_way.after_miss_lookups) << "no walk";

  // Seq 3000 at an address B is held down at: no way here, so the lookup looks past it and finds nothing newer.
  comes_to_be_held(3000, {at(39)});
  hold(peer, {at(39)});
  const DhtOpsStats before_none = dht->Stats();
  const auto no_way = after_miss();
  ASSERT_TRUE(no_way.has_value());
  EXPECT_FALSE(no_way->known) << "not dialled again";
  EXPECT_TRUE(no_way->nothing_newer);
  EXPECT_EQ(dht->Stats().after_miss_lookups, before_none.after_miss_lookups + 1) << "the walk looks past it";

  // Seq 4000 names relay C alone; B and C held down: no way here either (the minute's walk is spent: nothing newer).
  comes_to_be_held(4000, {}, {relay});
  hold(relay, {});
  const auto relays_held = after_miss();
  ASSERT_TRUE(relays_held.has_value());
  EXPECT_FALSE(relays_held->known) << "its relay held down: not taken as dialled-to";
  EXPECT_TRUE(relays_held->nothing_newer);

  // Seq 5000 names relay S alone, never held down (A's query peer): a way, so it is taken with no walk.
  comes_to_be_held(5000, {}, {s.host.LocalPeerId()});
  const DhtOpsStats before_relay = dht->Stats();
  const auto relay_way = after_miss();
  ASSERT_TRUE(relay_way.has_value());
  EXPECT_TRUE(relay_way->known) << "a relay not held down is a way";
  EXPECT_EQ(dht->Stats().after_miss_lookups, before_relay.after_miss_lookups) << "no walk";
}

// A record held that no lookup registered, naming no way but those the reach that missed tried here, was dialled in
// effect: the lookup after the miss looks past it (docs/DHT.md § 4.4), as past one held down. What a dial tried counts
// only since the reach started (a failure from before may be another reach's; with no reach started, nothing counts),
// and a relay the reach did not have is a way. The failure is a real one, on loopback: nobody outside is heard, so the
// reach record does not take it, and holds nothing down.
TEST_F(MeshPortTest, AfterAMissARecordHeldNamingOnlyWhatTheReachTriedIsLookedPast) {
  Node s;
  Node a;
  Node b;
  Node c; // a relay B names, never dialled here
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  ASSERT_TRUE(c.Start());
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(a, {s.host.LocalPeerId()}, false);
  const std::string peer = b.host.LocalPeerId();
  const std::string relay = c.host.LocalPeerId();
  const std::string old = "/ip4/127.0.0.1/udp/9/adp/2/p2p/" + peer;
  AmpDhtProtocol* dht = MeshHostInternal::AmpDht(a.host);
  ASSERT_NE(dht, nullptr);
  const auto after_miss = [&a, &peer](MeshConnectivity::ReachTried tried) {
    auto answers = std::make_shared<FoundAnswers>();
    a.connectivity.LookUpPeerAfterMiss(
        peer, std::move(tried), [answers](MeshConnectivity::PeerLookUp found) { answers->Fn()(std::move(found)); });
    return answers->Wait(10s);
  };
  const auto comes_to_be_held = [&](const int64_t seq, const std::vector<std::string>& relays = {}) {
    ASSERT_TRUE(WaitNothingHeld(*dht, peer));
    ASSERT_TRUE(StoreOwnRecord(b, s, seq, 5, {old}, relays));
    ASSERT_TRUE(DhtFinds(*dht, peer));
    ASSERT_EQ(dht->LocalRecord(peer).value_or(PeerRoutingRecord{}).seq, seq);
  };

  // A dial at the old address, proved (B was linked there before), fails, and nothing is held down.
  ASSERT_TRUE(a.connectivity.Dial()->RegisterEndpoints(peer, {old}));
  for (int i = 0; i < 500 && a.connectivity.Dial()->PreferredMultiaddr(peer) != old; ++i) {
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_EQ(a.connectivity.Dial()->PreferredMultiaddr(peer), old);
  auto failed = std::make_shared<std::promise<pp::amp::LinkRoe>>();
  auto dial = failed->get_future();
  pp::mesh::test::EnsureAssociation(a.host, peer, [failed](pp::amp::LinkRoe r) { failed->set_value(std::move(r)); });
  ASSERT_EQ(dial.wait_for(12s), std::future_status::ready);
  ASSERT_FALSE(dial.get());
  const PeerReachFacts facts = a.connectivity.ReachFacts(peer);
  ASSERT_EQ(facts.dial_failed_at, std::vector<std::string>{old}) << "a proved address, tried and failed";
  ASSERT_NE(facts.state, PeerReachState::Down) << "nobody outside heard: not taken";
  const int64_t tried_at = facts.dial_failed_at_ms;

  // Seq 2000 at the old address alone, and the reach started before the failure: looked past, nothing newer.
  comes_to_be_held(2000);
  const auto looked_past = after_miss({tried_at, {}});
  ASSERT_TRUE(looked_past.has_value());
  EXPECT_FALSE(looked_past->known) << "not dialled again";
  EXPECT_TRUE(looked_past->nothing_newer);

  // Seq 3000, the same address, and a reach that started after the failure: it tried nothing there, so it is dialled.
  comes_to_be_held(3000);
  const DhtOpsStats before_stale = dht->Stats();
  const auto stale = after_miss({tried_at + 1, {}});
  ASSERT_TRUE(stale.has_value());
  EXPECT_TRUE(stale->known) << "dialled";
  EXPECT_EQ(dht->Stats().after_miss_lookups, before_stale.after_miss_lookups) << "no walk";

  // Seq 4000, the old address and relay C: a relay the reach did not have is a way; one it had is not.
  comes_to_be_held(4000, {relay});
  const DhtOpsStats before_relay = dht->Stats();
  const auto relay_way = after_miss({tried_at, {}});
  ASSERT_TRUE(relay_way.has_value());
  EXPECT_TRUE(relay_way->known) << "a relay not tried is a way";
  EXPECT_EQ(dht->Stats().after_miss_lookups, before_relay.after_miss_lookups) << "no walk";
  comes_to_be_held(5000, {relay});
  const auto relay_tried = after_miss({tried_at, {relay}});
  ASSERT_TRUE(relay_tried.has_value());
  EXPECT_FALSE(relay_tried->known) << "its relay tried too: looked past";
  EXPECT_TRUE(relay_tried->nothing_newer);

  // Seq 6000, the old address, and no reach started (it found nothing to try): it tried nothing, so it is dialled.
  comes_to_be_held(6000);
  const DhtOpsStats before_none_started = dht->Stats();
  const auto none_started = after_miss({0, {}});
  ASSERT_TRUE(none_started.has_value());
  EXPECT_TRUE(none_started->known) << "dialled";
  EXPECT_EQ(dht->Stats().after_miss_lookups, before_none_started.after_miss_lookups) << "no walk";
}

// Amp dials a peer's candidates one at a time and tells each failed attempt as a Dropped of a link that never
// connected, at the address it went to: each earlier attempt before the next is dialled, so before the dial's
// DialFailed, and the last (the DialFailed's own link) after it. The reach record rests on that order
// (PeerReachRecord::DialClosing). It keeps every address tried, though nobody proved one for the peer, and holds nobody
// down for them.
TEST_F(MeshPortTest, AFailedDialsEarlierAttemptsAreToldBeforeItsDialFailedAndItsLastAfter) {
  struct Events {
    std::mutex mu;
    std::vector<pp::amp::LinkEvent> list;
  };
  auto events = std::make_shared<Events>(); // the listener lives as long as A's Amp stack
  Node a;
  Node b;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  const std::string peer = b.host.LocalPeerId();
  const std::string first = "/ip4/127.0.0.1/udp/9/adp/2/p2p/" + peer;
  const std::string second = "/ip4/127.0.0.1/udp/7/adp/2/p2p/" + peer;
  a.host.RunOnLane([&a, events, peer]() {
    (void)MeshHostInternal::Amp(a.host)->Runtime().AddLinkEventListener([events, peer](const pp::amp::LinkEvent& e) {
      if (e.dial_key == peer) {
        std::lock_guard lock(events->mu);
        events->list.push_back(e);
      }
    });
  });
  ASSERT_TRUE(static_cast<bool>(MeshHostInternal::Amp(a.host)->Runtime().RegisterEndpoints(
      peer, {first, second}, pp::amp::AddressProof::Unproven)));
  auto failed = std::make_shared<std::promise<pp::amp::LinkRoe>>();
  auto dial = failed->get_future();
  pp::mesh::test::EnsureAssociation(a.host, peer, [failed](pp::amp::LinkRoe r) { failed->set_value(std::move(r)); });
  ASSERT_EQ(dial.wait_for(25s), std::future_status::ready);
  ASSERT_FALSE(dial.get());

  const auto told = [events]() {
    std::lock_guard lock(events->mu);
    return events->list;
  };
  const auto index_of = [](const std::vector<pp::amp::LinkEvent>& list, const auto& is) {
    const auto it = std::find_if(list.begin(), list.end(), is);
    return it == list.end() ? -1 : static_cast<int>(it - list.begin());
  };
  std::vector<pp::amp::LinkEvent> list;
  int dial_failed = -1;
  int last_attempt = -1;
  for (int i = 0; i < 200 && last_attempt < 0; ++i) {
    list = told();
    dial_failed = index_of(list, [](const auto& e) { return e.kind == pp::amp::LinkEvent::Kind::DialFailed; });
    if (dial_failed >= 0) {
      const pp::amp::LinkHandle handle = list[static_cast<size_t>(dial_failed)].handle;
      last_attempt = index_of(
          list, [handle](const auto& e) { return e.kind == pp::amp::LinkEvent::Kind::Dropped && e.handle == handle; });
    }
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_GE(dial_failed, 0);
  ASSERT_GE(last_attempt, 0) << "the DialFailed's own link is dropped";
  EXPECT_GT(last_attempt, dial_failed) << "the last attempt, after the DialFailed";
  const pp::amp::LinkEvent& last = list[static_cast<size_t>(last_attempt)];
  EXPECT_FALSE(last.was_connected);
  EXPECT_TRUE(last.outbound);
  ASSERT_TRUE(last.remote.has_value());
  EXPECT_TRUE(list[static_cast<size_t>(dial_failed)].proved_addresses_tried.empty()) << "unproven";

  const pp::amp::LinkHandle last_handle = last.handle;
  const int earlier = index_of(list, [last_handle](const auto& e) {
    return e.kind == pp::amp::LinkEvent::Kind::Dropped && e.handle != last_handle && e.remote.has_value();
  });
  ASSERT_GE(earlier, 0) << "two candidates, two attempts";
  EXPECT_LT(earlier, dial_failed) << "an earlier attempt, before the DialFailed";
  const pp::amp::LinkEvent& attempt = list[static_cast<size_t>(earlier)];
  EXPECT_FALSE(attempt.was_connected);
  EXPECT_TRUE(attempt.outbound);
  EXPECT_NE(*attempt.remote, *last.remote) << "each attempt at its own address";
  for (const pp::adp::IpEndpoint& to : {*attempt.remote, *last.remote}) {
    EXPECT_TRUE(to == pp::adp::IpEndpoint::V4(127, 0, 0, 1, 9) || to == pp::adp::IpEndpoint::V4(127, 0, 0, 1, 7));
  }

  PeerReachFacts facts;
  for (int i = 0; i < 100 && facts.dial_tried.size() < 2; ++i) {
    facts = a.connectivity.ReachFacts(peer);
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_EQ(facts.dial_tried.size(), 2u);
  std::vector<std::string> tried{facts.dial_tried[0].address, facts.dial_tried[1].address};
  std::sort(tried.begin(), tried.end());
  std::vector<std::string> both{first, second};
  std::sort(both.begin(), both.end());
  EXPECT_EQ(tried, both);
  EXPECT_NE(facts.state, PeerReachState::Down) << "nobody proved one for the peer";
}

// A record held that names only an address this reach's dial tried, unproven, was dialled in effect, and the lookup
// after the miss looks past it (docs/DHT.md § 4.4). The lookup is asked as soon as the dial is answered, before Amp
// tells the dial's last attempt: it waits for that (PeerReachRecord::DialClosing), then reads it.
TEST_F(MeshPortTest, AfterAMissARecordHeldNamingOnlyAnAddressTriedUnprovenIsLookedPast) {
  Node s;
  Node a;
  Node b;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(a, {s.host.LocalPeerId()}, false);
  const std::string peer = b.host.LocalPeerId();
  const std::string old = "/ip4/127.0.0.1/udp/9/adp/2/p2p/" + peer;
  AmpDhtProtocol* dht = MeshHostInternal::AmpDht(a.host);
  ASSERT_NE(dht, nullptr);
  ASSERT_TRUE(StoreOwnRecord(b, s, 2000, 60, {old}));
  ASSERT_TRUE(DhtFinds(*dht, peer)) << "held here, registered by no lookup";

  ASSERT_TRUE(static_cast<bool>(
      MeshHostInternal::Amp(a.host)->Runtime().RegisterEndpoint(peer, old, pp::amp::AddressProof::Unproven)));
  const int64_t reach_started = PeerReachRecord::NowMs();
  auto answers = std::make_shared<FoundAnswers>();
  auto failed = std::make_shared<std::promise<pp::amp::LinkRoe>>();
  auto dial = failed->get_future();
  pp::mesh::test::EnsureAssociation(a.host, peer, [&a, peer, reach_started, answers, failed](pp::amp::LinkRoe r) {
    a.connectivity.LookUpPeerAfterMiss(
        peer, MeshConnectivity::ReachTried{reach_started, {}},
        [answers](MeshConnectivity::PeerLookUp found) { answers->Fn()(std::move(found)); });
    failed->set_value(std::move(r));
  });
  ASSERT_EQ(dial.wait_for(12s), std::future_status::ready);
  ASSERT_FALSE(dial.get());
  const auto looked_past = answers->Wait(10s);
  ASSERT_TRUE(looked_past.has_value());
  EXPECT_FALSE(looked_past->known) << "not dialled again";
  EXPECT_TRUE(looked_past->nothing_newer);
  EXPECT_TRUE(a.connectivity.ReachFacts(peer).dial_failed_at.empty()) << "no proved address was tried";
}

// A dial at an address the record held names fails, unproven (the record's own address: a peer that moved),
// and the open's lookup after a miss starts at once, beside the reach (docs/DHT.md § 4.4): it finds D's newer record,
// and the reach's next dial goes there, long before the reach's own budget is spent.
TEST_F(MeshPortTest, AnUnprovenMissAtAnAddressTheRecordHeldNamesStartsTheLookupBesideTheReach) {
  Node s;
  Node a;
  Node d;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(d.Start());
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(d.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(a, {s.host.LocalPeerId()}, false);
  auto held = std::make_shared<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>(); // released after the nodes
  auto held_mu = std::make_shared<std::mutex>();
  auto server = d.connectivity.Port(kEcho, pp::amp::BulkChannelPolicy());
  ASSERT_TRUE(server && server->Serve([held, held_mu](pp::amp::PortChannel channel) {
    std::lock_guard lock(*held_mu);
    held->push_back(std::move(channel.session));
  }));
  auto port = a.connectivity.Port(kEcho, pp::amp::BulkChannelPolicy());
  ASSERT_NE(port, nullptr);
  AmpDhtProtocol* dht = MeshHostInternal::AmpDht(a.host);
  ASSERT_NE(dht, nullptr);

  const std::string peer = d.host.LocalPeerId();
  const std::string moved_from = "/ip4/127.0.0.1/udp/9/adp/2/p2p/" + peer;
  ASSERT_TRUE(StoreOwnRecord(d, s, 1000, 60, {moved_from}));
  ASSERT_TRUE(DhtFinds(*dht, peer)) << "the old record, held here";
  ASSERT_TRUE(StoreOwnRecord(d, s, 2000, 60, {d.LoopbackMultiaddr()})) << "the newer one, at S only";
  ASSERT_TRUE(static_cast<bool>(
      MeshHostInternal::Amp(a.host)->Runtime().RegisterEndpoint(peer, moved_from, pp::amp::AddressProof::Unproven)));
  for (int i = 0; i < 500 && a.connectivity.Dial()->PreferredMultiaddr(peer) != moved_from; ++i) {
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_EQ(a.connectivity.Dial()->PreferredMultiaddr(peer), moved_from);

  const auto started = std::chrono::steady_clock::now();
  const auto opened = OpenAndWait(*port, peer, 20s);
  const auto took = std::chrono::steady_clock::now() - started;
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_LT(took, 11s)
      << "the reach's next dial went to the newer record's address; its 12 s direct budget was not spent";
  EXPECT_EQ(a.connectivity.Dial()->PreferredMultiaddr(peer), d.LoopbackMultiaddr()) << "D's newer record, registered";
}

// The record held names an address another node now holds: the dial there finishes its handshake as that node's
// identity and fails, unproven. The record knows the attempt by its dial's handle, not by the identity that answered,
// so the open's lookup after a miss still starts beside the reach and finds D's newer record.
TEST_F(MeshPortTest, AMissAtAnAddressAnotherIdentityAnswersStartsTheLookupBesideTheReach) {
  Node s;
  Node a;
  Node d;
  Node e; // holds D's old address
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(d.Start());
  ASSERT_TRUE(e.Start());
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(d.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(a, {s.host.LocalPeerId()}, false);
  auto held = std::make_shared<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>(); // released after the nodes
  auto held_mu = std::make_shared<std::mutex>();
  auto server = d.connectivity.Port(kEcho, pp::amp::BulkChannelPolicy());
  ASSERT_TRUE(server && server->Serve([held, held_mu](pp::amp::PortChannel channel) {
    std::lock_guard lock(*held_mu);
    held->push_back(std::move(channel.session));
  }));
  auto port = a.connectivity.Port(kEcho, pp::amp::BulkChannelPolicy());
  ASSERT_NE(port, nullptr);
  AmpDhtProtocol* dht = MeshHostInternal::AmpDht(a.host);
  ASSERT_NE(dht, nullptr);

  const std::string peer = d.host.LocalPeerId();
  const std::string at_e = e.LoopbackMultiaddr();
  const std::string moved_from = at_e.substr(0, at_e.find("/p2p/")) + "/p2p/" + peer;
  ASSERT_TRUE(StoreOwnRecord(d, s, 1000, 60, {moved_from}));
  ASSERT_TRUE(DhtFinds(*dht, peer)) << "the old record, held here";
  ASSERT_TRUE(StoreOwnRecord(d, s, 2000, 60, {d.LoopbackMultiaddr()})) << "the newer one, at S only";
  ASSERT_TRUE(static_cast<bool>(
      MeshHostInternal::Amp(a.host)->Runtime().RegisterEndpoint(peer, moved_from, pp::amp::AddressProof::Unproven)));
  for (int i = 0; i < 500 && a.connectivity.Dial()->PreferredMultiaddr(peer) != moved_from; ++i) {
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_EQ(a.connectivity.Dial()->PreferredMultiaddr(peer), moved_from);

  const DhtOpsStats before = dht->Stats();
  const auto opened = OpenAndWait(*port, peer, 20s);
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_EQ(a.connectivity.Dial()->PreferredMultiaddr(peer), d.LoopbackMultiaddr()) << "D's newer record, registered";
  EXPECT_GT(dht->Stats().after_miss_lookups, before.after_miss_lookups) << "the lookup after a miss found it";
  const PeerReachFacts facts = a.connectivity.ReachFacts(peer);
  EXPECT_TRUE(a.connectivity.ReachFacts(e.host.LocalPeerId()).dial_tried.empty()) << "nothing for E's identity";
  EXPECT_TRUE(facts.dial_tried.empty()) << "D was reached: a connect clears what the dials tried";
}

// A newer signed record registered while a direct dial to an address it does not name is under way cuts that dial,
// and a fresh one starts where the record says (docs/PEER_REACH.md § 4.4): the dial's caller hears it was aborted, the
// peer is reached, and the reach record takes nothing from the cut. An older record cuts nothing: the dial runs on,
// and goes on to the registered list once its address fails. Each reads by how the attempt at the silent address
// ends: a cut's as Displaced (the fresh dial takes its place), one the dial ran on past as HandshakeTimeout. B stores
// its records at S by hand.
TEST_F(MeshPortTest, ANewerRecordCutsADialToAnAddressItDoesNotNameAndAnOlderOneDoesNot) {
  Node s;
  Node a;
  Node b;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(a, {s.host.LocalPeerId()}, false);
  const std::string peer = b.host.LocalPeerId();
  const std::string silent = "/ip4/127.0.0.1/udp/9/adp/2/p2p/" + peer; // answers nothing: a dial runs its budget
  AmpDhtProtocol* dht = MeshHostInternal::AmpDht(a.host);
  ASSERT_NE(dht, nullptr);
  struct Ends {
    std::mutex mu;
    std::vector<pp::amp::LinkDropReason> list;
  };
  auto ends = std::make_shared<Ends>(); // the listener lives as long as A's Amp stack
  a.host.RunOnLane([&a, ends, peer]() {
    (void)MeshHostInternal::Amp(a.host)->Runtime().AddLinkEventListener([ends, peer](const pp::amp::LinkEvent& e) {
      if (e.kind == pp::amp::LinkEvent::Kind::Dropped && e.dial_key == peer && !e.was_connected && e.remote &&
          e.remote->port == 9) {
        std::lock_guard lock(ends->mu);
        ends->list.push_back(e.reason);
      }
    });
  });
  const auto ended = [ends]() {
    std::lock_guard lock(ends->mu);
    return ends->list.size();
  };
  // How the attempts at the silent address after the first `from` ended, once one has (or `within` has passed).
  const auto ends_after = [ends](const size_t from, const std::chrono::milliseconds within) {
    const auto until = std::chrono::steady_clock::now() + within;
    for (;;) {
      {
        std::lock_guard lock(ends->mu);
        if (ends->list.size() > from || std::chrono::steady_clock::now() >= until) {
          return std::vector<pp::amp::LinkDropReason>(ends->list.begin() + std::min(from, ends->list.size()),
                                                      ends->list.end());
        }
      }
      std::this_thread::sleep_for(10ms);
    }
  };
  const std::vector<pp::amp::LinkDropReason> ran_out{pp::amp::LinkDropReason::HandshakeTimeout};
  const auto dial = [&a, &peer]() {
    auto result = std::make_shared<std::promise<pp::amp::LinkRoe>>();
    pp::mesh::test::EnsureAssociation(a.host, peer, [result](pp::amp::LinkRoe r) { result->set_value(std::move(r)); });
    return result->get_future();
  };
  const auto after_miss = [&a, &peer]() {
    auto answers = std::make_shared<FoundAnswers>();
    a.connectivity.LookUpPeerAfterMiss(
        peer, [answers](MeshConnectivity::PeerLookUp found) { answers->Fn()(std::move(found)); });
    return answers->Wait(10s);
  };
  // The dial registry posts its write to the io lane: a dial started before it lands finds no address.
  const auto registered_at = [&a, &peer](const std::string& multiaddr) {
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (a.connectivity.Dial()->PreferredMultiaddr(peer) != multiaddr && std::chrono::steady_clock::now() < until) {
      std::this_thread::sleep_for(10ms);
    }
    return a.connectivity.Dial()->PreferredMultiaddr(peer) == multiaddr;
  };
  const auto connected = [&a, &peer](const std::chrono::milliseconds within) {
    const auto until = std::chrono::steady_clock::now() + within;
    while (!a.connectivity.Dial()->IsConnected(peer) && std::chrono::steady_clock::now() < until) {
      std::this_thread::sleep_for(20ms);
    }
    return a.connectivity.Dial()->IsConnected(peer);
  };
  // Amp drops a link asked for at its next tick: until then the link is up, and a dial is answered by it at once.
  const auto dropped = [&a, &peer]() {
    a.connectivity.Dial()->DropLink(peer);
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (a.connectivity.Dial()->IsConnected(peer) && std::chrono::steady_clock::now() < until) {
      std::this_thread::sleep_for(10ms);
    }
    return !a.connectivity.Dial()->IsConnected(peer);
  };

  // A dials B at an address that answers nothing; B's record, seq 1000 at its own address, is found meanwhile. None was
  // registered before it: it is newer, and cuts the dial.
  ASSERT_TRUE(a.connectivity.Dial()->RegisterEndpoints(peer, {silent}));
  ASSERT_TRUE(registered_at(silent));
  const size_t before_cut = ended();
  auto cut = dial();
  std::this_thread::sleep_for(200ms); // the dial is under way
  ASSERT_EQ(cut.wait_for(0ms), std::future_status::timeout);
  ASSERT_TRUE(StoreOwnRecord(b, s, 1000, 5, {b.LoopbackMultiaddr()}));
  const auto found = after_miss();
  ASSERT_TRUE(found.has_value());
  ASSERT_TRUE(found->known);
  ASSERT_EQ(cut.wait_for(3s), std::future_status::ready) << "well inside the dial's own budget";
  const pp::amp::LinkRoe aborted = cut.get();
  ASSERT_FALSE(aborted);
  EXPECT_EQ(aborted.error().message, "amp link: dial aborted");
  const auto cut_ends = ends_after(before_cut, 3s);
  ASSERT_FALSE(cut_ends.empty());
  EXPECT_EQ(cut_ends.front(), pp::amp::LinkDropReason::Displaced) << "the cut's fresh dial ends the attempt there";
  EXPECT_TRUE(connected(3s)) << "the fresh dial reaches B where the record says";
  EXPECT_NE(a.connectivity.ReachFacts(peer).state, PeerReachState::Down) << "the cut is no failure of B's";

  // Seq 2000 names the silent address; A registers it (newer than 1000), and dials it once 2000 is no longer held.
  ASSERT_TRUE(dropped());
  ASSERT_TRUE(WaitNothingHeld(*dht, peer));
  ASSERT_TRUE(StoreOwnRecord(b, s, 2000, 5, {silent}));
  ASSERT_TRUE(DhtFinds(*dht, peer));
  const auto registered = after_miss();
  ASSERT_TRUE(registered.has_value());
  ASSERT_TRUE(registered->known);
  ASSERT_TRUE(registered_at(silent));
  ASSERT_TRUE(WaitNothingHeld(*dht, peer));
  const size_t before_older = ended();
  auto runs_on = dial();
  std::this_thread::sleep_for(200ms);
  ASSERT_EQ(runs_on.wait_for(0ms), std::future_status::timeout);
  // Seq 1500 at B's own address comes to be held, and is registered: older than 2000, it cuts nothing.
  ASSERT_TRUE(StoreOwnRecord(b, s, 1500, 5, {b.LoopbackMultiaddr()}));
  ASSERT_TRUE(DhtFinds(*dht, peer));
  const auto older = after_miss();
  ASSERT_TRUE(older.has_value());
  ASSERT_TRUE(older->known);
  ASSERT_EQ(runs_on.wait_for(15s), std::future_status::ready);
  const pp::amp::LinkRoe went_on = runs_on.get();
  EXPECT_TRUE(went_on) << "past the silent address, the same dial reaches B at the list registered meanwhile: "
                       << (went_on ? std::string() : went_on.error().message);
  EXPECT_EQ(ends_after(before_older, 3s), ran_out) << "the older record cuts nothing: its attempt ran its budget";

  // A record held that no lookup registered cuts as a found one does: A dials another silent address, and seq 3000,
  // naming the first, comes to be held and is registered after a miss (newer than 2000).
  const std::string other_silent = "/ip4/127.0.0.1/udp/19/adp/2/p2p/" + peer;
  ASSERT_TRUE(dropped());
  ASSERT_TRUE(a.connectivity.Dial()->RegisterEndpoints(peer, {other_silent}));
  ASSERT_TRUE(registered_at(other_silent));
  ASSERT_TRUE(WaitNothingHeld(*dht, peer));
  auto held_cut = dial();
  std::this_thread::sleep_for(200ms);
  ASSERT_EQ(held_cut.wait_for(0ms), std::future_status::timeout);
  ASSERT_TRUE(StoreOwnRecord(b, s, 3000, 5, {silent}));
  ASSERT_TRUE(DhtFinds(*dht, peer));
  const auto third = after_miss();
  ASSERT_TRUE(third.has_value());
  ASSERT_TRUE(third->known);
  ASSERT_EQ(held_cut.wait_for(3s), std::future_status::ready);
  const pp::amp::LinkRoe held_aborted = held_cut.get();
  ASSERT_FALSE(held_aborted);
  EXPECT_EQ(held_aborted.error().message, "amp link: dial aborted");
  ASSERT_TRUE(registered_at(silent));
  const size_t before_abort = ended();
  pp::mesh::test::AbortInflightDial(a.host, peer); // the fresh dial the cut started, to the silent address
  ASSERT_FALSE(ends_after(before_abort, 3s).empty()) << "its attempt at the silent address ended";

  // Then 3000 issued again at B's own address: the same seq, not newer, so it cuts nothing either.
  ASSERT_TRUE(WaitNothingHeld(*dht, peer));
  const size_t before_same = ended();
  auto same_seq = dial();
  std::this_thread::sleep_for(200ms);
  ASSERT_EQ(same_seq.wait_for(0ms), std::future_status::timeout);
  ASSERT_TRUE(StoreOwnRecord(b, s, 3000, 5, {b.LoopbackMultiaddr()}));
  ASSERT_TRUE(DhtFinds(*dht, peer));
  const auto again = after_miss();
  ASSERT_TRUE(again.has_value());
  ASSERT_TRUE(again->known) << "issued at another time: another record, registered";
  ASSERT_EQ(same_seq.wait_for(15s), std::future_status::ready);
  const pp::amp::LinkRoe same_went_on = same_seq.get();
  EXPECT_TRUE(same_went_on) << (same_went_on ? std::string() : same_went_on.error().message);
  EXPECT_EQ(ends_after(before_same, 3s), ran_out) << "the same seq cuts nothing: its attempt ran its budget";
}

// A list registered while a dial is out that names the address under way after another: the dial goes on to the
// other, untried, reaches B there, and A's reach record holds no mark from it: nothing taken, nothing unanswered, no
// failed dial. The facts are read once the record has heard the silent attempt's end and B's link.
TEST_F(MeshPortTest, AListRegisteredMidDialWithTheAddressUnderWayLastIsReachedWithNoReachMark) {
  struct Told {
    std::mutex mu;
    std::condition_variable cv;
    bool silent_ended = false; // the attempt at the silent address: a Dropped of a link that never connected
    bool dial_ended = false;   // B's Connected, or the dial's DialFailed
  };
  auto told = std::make_shared<Told>(); // the listener lives as long as A's Amp stack
  Node a;
  Node b;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  const std::string peer = b.host.LocalPeerId();
  const std::string silent = "/ip4/127.0.0.1/udp/9/adp/2/p2p/" + peer; // answers nothing
  // Added after the reach record's own listener, on the same lane: an event this one hears, the record has been told.
  a.host.RunOnLane([&a, told, peer]() {
    (void)MeshHostInternal::Amp(a.host)->Runtime().AddLinkEventListener([told, peer](const pp::amp::LinkEvent& e) {
      std::lock_guard lock(told->mu);
      if (e.kind == pp::amp::LinkEvent::Kind::Dropped && e.dial_key == peer && !e.was_connected && e.remote &&
          e.remote->port == 9) {
        told->silent_ended = true;
      } else if ((e.kind == pp::amp::LinkEvent::Kind::Connected && e.peer_id == peer) ||
                 (e.kind == pp::amp::LinkEvent::Kind::DialFailed && e.dial_key == peer)) {
        told->dial_ended = true;
      }
      told->cv.notify_all();
    });
  });
  const auto registered_at = [&a, &peer](const std::string& multiaddr) {
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (a.connectivity.Dial()->PreferredMultiaddr(peer) != multiaddr && std::chrono::steady_clock::now() < until) {
      std::this_thread::sleep_for(10ms);
    }
    return a.connectivity.Dial()->PreferredMultiaddr(peer) == multiaddr;
  };
  ASSERT_TRUE(a.connectivity.Dial()->RegisterEndpoints(peer, {silent}));
  ASSERT_TRUE(registered_at(silent));
  const PeerReachRecordStats before = a.connectivity.ReachRecord().Stats();
  auto result = std::make_shared<std::promise<pp::amp::LinkRoe>>();
  auto dial = result->get_future();
  pp::mesh::test::EnsureAssociation(a.host, peer, [result](pp::amp::LinkRoe r) { result->set_value(std::move(r)); });
  std::this_thread::sleep_for(200ms); // the dial is under way, at the silent address
  ASSERT_EQ(dial.wait_for(0ms), std::future_status::timeout);
  ASSERT_TRUE(a.connectivity.Dial()->RegisterEndpoints(peer, {b.LoopbackMultiaddr(), silent}));
  ASSERT_EQ(dial.wait_for(15s), std::future_status::ready);
  const pp::amp::LinkRoe reached = dial.get();
  EXPECT_TRUE(reached) << (reached ? std::string() : reached.error().message);
  {
    std::unique_lock lock(told->mu);
    ASSERT_TRUE(told->cv.wait_for(lock, 5s, [&told] { return told->silent_ended && told->dial_ended; }))
        << "the silent attempt's end and the dial's, told";
  }
  auto marker = std::make_shared<std::promise<void>>();
  auto lane_ran = marker->get_future();
  a.host.IoLane()->Post([marker] { marker->set_value(); }); // behind both events' listeners
  ASSERT_EQ(lane_ran.wait_for(5s), std::future_status::ready);

  const PeerReachFacts facts = a.connectivity.ReachFacts(peer);
  EXPECT_NE(facts.state, PeerReachState::Down);
  EXPECT_EQ(facts.fails_in_row, 0);
  EXPECT_TRUE(facts.failed_at.empty());
  EXPECT_EQ(facts.unanswered_at_ms, 0) << "nothing unanswered";
  EXPECT_TRUE(facts.dial_failed_at.empty()) << "no failed dial";
  EXPECT_TRUE(facts.dial_tried.empty()) << "B was reached: a connect clears what the dials tried";
  const PeerReachRecordStats after = a.connectivity.ReachRecord().Stats();
  EXPECT_EQ(after.failures_taken, before.failures_taken);
  EXPECT_EQ(after.failures_not_taken_unproven, before.failures_not_taken_unproven);
  EXPECT_EQ(after.failures_not_taken_nobody_heard, before.failures_not_taken_nobody_heard);
}

// A failed dial the reach record takes starts the open's lookup after a miss at once, beside the reach (docs/DHT.md
// § 4.4): B's proved address now answers as another host (C), the record takes that, the lookup finds B's record at its
// own address, and the reach's next dial goes there, long before the reach's own budget is spent. A miss at unproven
// addresses only (D's, registered unproven, answers nothing) starts nothing early: D's record, at its own address, is
// not looked up before the open's deadline.
TEST_F(MeshPortTest, AMissTheReachRecordTakesStartsTheLookupBesideTheReach) {
  Node s;
  Node a;
  Node b;
  Node c;
  Node d;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  ASSERT_TRUE(c.Start());
  ASSERT_TRUE(d.Start());
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ASSERT_TRUE(d.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(a, {s.host.LocalPeerId()}, false);
  auto held = std::make_shared<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>(); // released after the nodes
  auto held_mu = std::make_shared<std::mutex>();
  const auto serve = [held, held_mu](Node& node) {
    auto server = node.connectivity.Port(kEcho, pp::amp::BulkChannelPolicy());
    const bool serving = server && server->Serve([held, held_mu](pp::amp::PortChannel channel) {
      std::lock_guard lock(*held_mu);
      held->push_back(std::move(channel.session));
    });
    return serving ? server : nullptr; // a port serves while it is held
  };
  const auto b_server = serve(b);
  const auto d_server = serve(d);
  ASSERT_NE(b_server, nullptr);
  ASSERT_NE(d_server, nullptr);
  auto port = a.connectivity.Port(kEcho, pp::amp::BulkChannelPolicy());
  ASSERT_NE(port, nullptr);
  const auto registered_at = [&a](const std::string& peer, const std::string& multiaddr) {
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (a.connectivity.Dial()->PreferredMultiaddr(peer) != multiaddr && std::chrono::steady_clock::now() < until) {
      std::this_thread::sleep_for(10ms);
    }
    return a.connectivity.Dial()->PreferredMultiaddr(peer) == multiaddr;
  };

  // D: an address that answers nothing, unproven. The reach's dial there fails at its handshake timeout (8 s), a miss
  // that says nothing of D; its next dial, 1.5 s on, goes to the same address, and the open's deadline comes before it
  // fails.
  const std::string quiet_peer = d.host.LocalPeerId();
  const std::string silent = "/ip4/127.0.0.1/udp/9/adp/2/p2p/" + quiet_peer;
  ASSERT_TRUE(StoreOwnRecord(d, s, 1000, 60, {d.LoopbackMultiaddr()}));
  ASSERT_TRUE(static_cast<bool>(
      MeshHostInternal::Amp(a.host)->Runtime().RegisterEndpoint(quiet_peer, silent, pp::amp::AddressProof::Unproven)));
  ASSERT_TRUE(registered_at(quiet_peer, silent));
  const auto quiet = OpenAndWait(*port, quiet_peer, 11s);
  ASSERT_TRUE(quiet.has_value());
  EXPECT_FALSE(*quiet) << "not reached inside the reach's direct budget";
  EXPECT_EQ(a.connectivity.Dial()->PreferredMultiaddr(quiet_peer), silent) << "unproven only: nothing looked up";

  // B: C's address under B's PeerId, proved. C answers as itself: a miss the record takes.
  const std::string peer = b.host.LocalPeerId();
  std::string answered_by_c = c.LoopbackMultiaddr().substr(0, c.LoopbackMultiaddr().find("/p2p/"));
  answered_by_c += "/p2p/";
  answered_by_c += peer;
  ASSERT_TRUE(StoreOwnRecord(b, s, 1000, 60, {b.LoopbackMultiaddr()}));
  ASSERT_TRUE(a.connectivity.Dial()->RegisterEndpoints(peer, {answered_by_c}));
  ASSERT_TRUE(registered_at(peer, answered_by_c));
  const auto started = std::chrono::steady_clock::now();
  const auto opened = OpenAndWait(*port, peer, 20s);
  const auto took = std::chrono::steady_clock::now() - started;
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_LT(took, 8s) << "the reach's next dial went to the record's address; its 12 s direct budget was not spent";
  EXPECT_EQ(a.connectivity.Dial()->PreferredMultiaddr(peer), b.LoopbackMultiaddr()) << "B's record, registered";
  EXPECT_EQ(a.connectivity.ReachFacts(peer).state, PeerReachState::Live);
}

// The lookup beside a reach looks up no peer outside the audience either. B is a contact when its open starts, so the
// reach dials the address held for it, where C answers as itself: a miss the reach record takes, which starts the
// lookup beside the reach. B leaves the audience as that dial's attempt ends, before the lookup beside the reach runs:
// nothing is looked up, and B's address stays the one the open started with.
TEST_F(MeshPortTest, TheLookupBesideAReachLooksUpNoPeerOutsideTheAudience) {
  Node s;
  Node a;
  Node b;
  Node c;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  ASSERT_TRUE(c.Start());
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(a, {s.host.LocalPeerId()}, false);
  auto port = a.connectivity.Port(kEcho, pp::amp::BulkChannelPolicy());
  ASSERT_NE(port, nullptr);
  const std::string peer = b.host.LocalPeerId();
  std::string answered_by_c = c.LoopbackMultiaddr().substr(0, c.LoopbackMultiaddr().find("/p2p/"));
  answered_by_c += "/p2p/";
  answered_by_c += peer;
  ASSERT_TRUE(StoreOwnRecord(b, s, 1000, 60, {b.LoopbackMultiaddr()}));

  AddressDisclosurePolicy with_b;
  with_b.audience = DirectAudience::Contacts;
  with_b.contacts.insert(peer);
  AddressDisclosurePolicy not_friendly = with_b;
  not_friendly.audience = DirectAudience::Friendly;
  AddressDisclosurePolicy unknown;
  for (const auto& [name, outside] : std::vector<std::pair<const char*, AddressDisclosurePolicy>>{
           {"a contact not marked Friendly", not_friendly}, {"a peer the policy does not know", unknown}}) {
    ASSERT_TRUE(a.connectivity.Dial()->RegisterEndpoints(peer, {answered_by_c})) << name;
    AddressDisclosureGate gate;
    gate.Publish(with_b);
    a.host.SetAddressDisclosure(&gate);
    auto left = std::make_shared<std::atomic<bool>>(false);
    // The listener outlives this case (one per stack): it acts once, for this case's gate, while `left` is unset.
    (void)MeshHostInternal::Amp(a.host)->Runtime().AddLinkEventListener(
        [left, peer, gate_at = &gate, outside](const pp::amp::LinkEvent& e) {
          if ((e.peer_id == peer || e.dial_key == peer) && e.kind != pp::amp::LinkEvent::Kind::Connected &&
              !left->exchange(true)) {
            gate_at->Publish(outside); // as the dial's attempt ends, on the lane
          }
        });
    const auto opened = OpenAndWait(*port, peer, 12s);
    ASSERT_TRUE(opened.has_value()) << name;
    ASSERT_TRUE(left->load()) << name << ": the reach dialled B's held address";
    std::this_thread::sleep_for(1500ms); // a lookup of B at S answers within a few ms here
    EXPECT_NE(a.connectivity.Dial()->PreferredMultiaddr(peer), b.LoopbackMultiaddr())
        << name << ": B's record was looked up beside the reach";
    a.host.SetAddressDisclosure(nullptr);
  }
}

/** A private IPv4 of this host's own that a dial reaches (on one of its /24s, OnOurLan), or none. */
std::optional<std::string> OwnLanHost() {
  for (const std::string& host : CollectAmpDialLocalContext().lan_ipv4_hosts) {
    if (!IsLikelyUndialableLanIpv4(host)) {
      return host;
    }
  }
  return std::nullopt;
}

/** `multiaddr` ("/ip4/127.0.0.1/...") at `host` instead: a node bound to every address answers there too. */
std::string AtHost(const std::string& host, const std::string& multiaddr) {
  const std::string loopback = "/ip4/127.0.0.1/";
  return "/ip4/" + host + "/" + multiaddr.substr(loopback.size());
}

// A seed the host starts with is registered as it starts (MB001), before its DHT's first walk: the walk that publishes
// the host's own record reaches the seed at once, not at the publish retry (10 s) after a first walk that could reach
// nobody.
TEST_F(MeshPortTest, ASeedTheHostStartsWithIsReachedByItsFirstPublish) {
  const std::optional<std::string> lan = OwnLanHost();
  if (!lan) {
    GTEST_SKIP() << "no private IPv4 of this host's own to name a seed at (a loopback seed is not used)";
  }
  Node s;
  ASSERT_TRUE(s.Start());
  ConfigureDht(s, {}, true);
  Node a;
  a.seeds = {AtHost(*lan, s.LoopbackMultiaddr())};
  ASSERT_TRUE(a.Start());
  const std::string seed = s.host.LocalPeerId();
  EXPECT_TRUE(MeshHostInternal::Amp(a.host)->Runtime().GetLinkSnapshot(seed).has_endpoint) << "registered by Start";

  AmpDhtProtocolConfig config; // no query peers of its own: the host's seeds (MB001)
  config.local_peer_id = a.host.LocalPeerId();
  config.listen_multiaddrs = {a.LoopbackMultiaddr()};
  config.current_listen_multiaddrs = [ma = a.LoopbackMultiaddr()]() { return std::vector<std::string>{ma}; };
  config.device_signing_secret = a.secret_key;
  config.device_signing_public = a.public_key;
  config.participate = true;
  const auto configured = std::chrono::steady_clock::now();
  a.host.ConfigureAmpDht(std::move(config));
  bool held = false;
  while (!held && std::chrono::steady_clock::now() < configured + 5s) {
    for (const PeerRoutingRecord& record : s.host.DhtNodes()) {
      held = held || record.peer_id == a.host.LocalPeerId();
    }
    std::this_thread::sleep_for(50ms);
  }
  EXPECT_TRUE(held) << "the first publish reached the seed, inside the 10 s retry";
}

// A start that fails (here: no device keys) leaves no seeds named: none to relay through, none to ask.
TEST_F(MeshPortTest, AHostThatDidNotStartNamesNoSeeds) {
  Node s;
  ASSERT_TRUE(s.Start());
  MetricsRegistry metrics;
  MeshHost host{MeshExecutors{}, metrics};
  MeshHostConfig config;
  config.mesh_enabled = true;
  config.bootstrap_peers = {AtHost("192.168.77.9", s.LoopbackMultiaddr())};
  ASSERT_FALSE(host.Start(config));
  EXPECT_TRUE(host.EffectiveSeeds().empty());
  EXPECT_TRUE(host.QueryPeerKeys().empty());
}

// What a host starts with is in place before its services run: a host started with an advertised address names it
// first in its own directory row, from the first request another node makes.
TEST_F(MeshPortTest, AHostStartedWithAnAdvertisedAddressServesItInItsOwnRowFromTheFirstRequest) {
  const std::string advertised = "/ip4/203.0.113.7/udp/4001/adp/2";
  Node s;
  Node a;
  a.advertised = {advertised};
  MeshOwnRow own;
  own.account_id = "account:node-a";
  own.capabilities.dht = true;
  a.host.SetOwnDirectoryRow(own); // before the start: served as soon as the directory is
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  AmpDirectoryProtocolConfig served;
  served.local_peer_id = a.host.LocalPeerId();
  a.host.ConfigureAmpDirectory(served);
  a.host.RefreshAmpDirectoryHosting(true);

  ASSERT_TRUE(s.host.RegisterEndpoint(a.host.LocalPeerId(), a.LoopbackMultiaddr()));
  const MeshRegistration provider = s.host.AddQueryPeers({a.host.LocalPeerId()}, MeshQueryPeerRank::BeforeDerived);
  AmpDirectoryProtocolConfig client;
  client.local_peer_id = s.host.LocalPeerId();
  s.host.ConfigureAmpDirectory(client);
  auto listed = std::make_shared<std::promise<MeshHost::DirectoryNodesRoe>>();
  auto answer = listed->get_future();
  s.host.ListDirectoryNodes([listed](MeshHost::DirectoryNodesRoe r) { listed->set_value(std::move(r)); });
  ASSERT_EQ(answer.wait_for(10s), std::future_status::ready);
  const MeshHost::DirectoryNodesRoe nodes = answer.get();
  ASSERT_TRUE(nodes) << nodes.error().message;
  ASSERT_EQ(nodes.value().size(), 1u);
  ASSERT_FALSE(nodes.value()[0].endpoints.empty());
  ASSERT_FALSE(nodes.value()[0].endpoints[0].multiaddrs.empty());
  EXPECT_EQ(nodes.value()[0].endpoints[0].multiaddrs.front(), advertised) << "the operator's word first";
}

/** Three nodes and B's served echo, for the open's lookup beside the reach: S holds the DHT, A asks it. */
struct BesideTheReach {
  Node s;
  Node a;
  Node b;
  Node c;
  std::shared_ptr<std::vector<std::shared_ptr<pp::amp::ChannelSession>>> held =
      std::make_shared<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>(); // released after the nodes
  std::shared_ptr<std::mutex> held_mu = std::make_shared<std::mutex>();
  std::shared_ptr<MeshPort> server;
  std::shared_ptr<MeshPort> port;
  std::string peer;
  /** C's address under B's PeerId: C answers as itself, a miss the reach record takes. */
  std::string answered_by_c;

  /** `a_hears_nobody`: A knows S only at an address where nothing answers, so none of A's DHT asks is answered. */
  bool Start(const bool a_hears_nobody = false) {
    if (!s.Start() || !a.Start() || !b.Start() || !c.Start()) {
      return false;
    }
    ConfigureDht(s, {}, true);
    const std::string s_for_a =
        a_hears_nobody ? "/ip4/127.0.0.1/udp/9/adp/2/p2p/" + s.host.LocalPeerId() : s.LoopbackMultiaddr();
    if (!b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()) ||
        !a.host.RegisterEndpoint(s.host.LocalPeerId(), s_for_a)) {
      return false;
    }
    ConfigureDht(a, {s.host.LocalPeerId()}, false);
    server = b.connectivity.Port(kEcho, pp::amp::BulkChannelPolicy());
    if (!server || !server->Serve([held = held, held_mu = held_mu](pp::amp::PortChannel channel) {
          std::lock_guard lock(*held_mu);
          held->push_back(std::move(channel.session));
        })) {
      return false;
    }
    port = a.connectivity.Port(kEcho, pp::amp::BulkChannelPolicy());
    peer = b.host.LocalPeerId();
    answered_by_c = c.LoopbackMultiaddr().substr(0, c.LoopbackMultiaddr().find("/p2p/")) + "/p2p/" + peer;
    return port != nullptr;
  }
  bool RegisteredAt(const std::string& multiaddr) {
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (a.connectivity.Dial()->PreferredMultiaddr(peer) != multiaddr && std::chrono::steady_clock::now() < until) {
      std::this_thread::sleep_for(10ms);
    }
    return a.connectivity.Dial()->PreferredMultiaddr(peer) == multiaddr;
  }
};

// The reach misses while the lookup after a miss, started beside it, still walks (docs/DHT.md § 4.4): the open keeps
// the reach's failure until the lookup answers. The lookup registers B's record, so the open reaches once more, and B
// is reached at the record's address. The lookup is held until the reach has missed: its dials 2 s here, then its
// circuit's budget (16 s; with no relay the circuit misses at once, and the peer's own dial may still land).
TEST_F(MeshPortTest, AReachThatMissesWhileTheLookupBesideItWalksWaitsForTheLookup) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  net.port->SetReachDialBudgetMsForTest(2000);
  struct Hold {
    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::function<void()>> gos;
  };
  auto hold = std::make_shared<Hold>();
  net.a.connectivity.HoldLookUpsAfterMissForTest([hold](std::function<void()> go) {
    std::lock_guard lock(hold->mu);
    hold->gos.push_back(std::move(go));
    hold->cv.notify_all();
  });
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.b.LoopbackMultiaddr()}));
  ASSERT_TRUE(net.a.connectivity.Dial()->RegisterEndpoints(net.peer, {net.answered_by_c}));
  ASSERT_TRUE(net.RegisteredAt(net.answered_by_c));
  auto answer = std::make_shared<std::promise<MeshPortOpenRoe>>();
  auto opened = answer->get_future();
  net.port->Open(net.peer, 40s, {}, [answer](MeshPortOpenRoe r) { answer->set_value(std::move(r)); });
  std::function<void()> go;
  {
    std::unique_lock lock(hold->mu);
    ASSERT_TRUE(hold->cv.wait_for(lock, 5s, [&] { return !hold->gos.empty(); })) << "the taken miss starts it";
    go = hold->gos.front();
  }
  EXPECT_EQ(opened.wait_for(22s), std::future_status::timeout) << "the reach missed: its failure waits for the lookup";
  net.a.connectivity.HoldLookUpsAfterMissForTest({});
  go();
  ASSERT_EQ(opened.wait_for(10s), std::future_status::ready);
  const MeshPortOpenRoe result = opened.get();
  ASSERT_TRUE(result) << result.error().message;
  EXPECT_EQ(net.a.connectivity.Dial()->PreferredMultiaddr(net.peer), net.b.LoopbackMultiaddr());
  std::lock_guard lock(hold->mu);
  EXPECT_EQ(hold->gos.size(), 1u) << "one lookup after a miss";
}

// The reach misses after the lookup beside it registered a record: the open reaches once more, as after any lookup
// after a miss, and no more (docs/DHT.md § 4.4). B's record names the address that fails (C's, under B's PeerId), so
// every reach misses (each about 18 s here: its dials 2 s, then its circuit's budget, 16 s): the open fails with the
// reach's failure after two reaches, not three, and before its deadline.
TEST_F(MeshPortTest, AReachThatMissesAfterTheLookupBesideItFoundARecordReachesOnceMore) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  net.port->SetReachDialBudgetMsForTest(2000);
  auto lookups = std::make_shared<std::atomic<int>>(0);
  net.a.connectivity.HoldLookUpsAfterMissForTest([lookups](const std::function<void()>& go) {
    ++*lookups;
    go();
  });
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.answered_by_c}));
  ASSERT_TRUE(net.a.connectivity.Dial()->RegisterEndpoints(net.peer, {net.answered_by_c}));
  ASSERT_TRUE(net.RegisteredAt(net.answered_by_c));
  const auto started = std::chrono::steady_clock::now();
  const auto opened = OpenAndWait(*net.port, net.peer, 60s);
  const auto took = std::chrono::steady_clock::now() - started;
  net.a.connectivity.HoldLookUpsAfterMissForTest({});
  ASSERT_TRUE(opened.has_value());
  ASSERT_FALSE(*opened);
  EXPECT_EQ(opened->error().message.find("not reached in time"), std::string::npos)
      << "the reach's own failure: " << opened->error().message;
  EXPECT_EQ(lookups->load(), 1) << "one lookup after a miss";
  EXPECT_EQ(net.port->ReachesStartedForTest(), 2U) << "one reach more after the lookup's record, and no third";
  EXPECT_LT(took, 50s) << "two reaches of about 18 s each, and the lookup";
}

// The lookup beside the reach finds nothing newer than the record a lookup registered (B's, naming the address that
// fails: C's, under B's PeerId): the reach misses, and the open's failure says the DHT holds nothing newer, as the
// lookup after the reach says it (docs/DHT.md § 4.4). One lookup after the miss, and one reach.
TEST_F(MeshPortTest, AnOpenWhoseLookupBesideTheReachFoundNothingNewerSaysSo) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  net.port->SetReachDialBudgetMsForTest(2000);
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.answered_by_c}));
  auto registered = std::make_shared<std::promise<bool>>();
  net.a.connectivity.LookUpPeer(net.peer, [registered](bool known) { registered->set_value(known); });
  ASSERT_TRUE(registered->get_future().get()) << "B's record, registered by a lookup";
  ASSERT_TRUE(net.a.connectivity.Dial()->RegisterEndpoints(net.peer, {net.answered_by_c}));
  ASSERT_TRUE(net.RegisteredAt(net.answered_by_c));
  auto lookups = std::make_shared<std::atomic<int>>(0);
  net.a.connectivity.HoldLookUpsAfterMissForTest([lookups](const std::function<void()>& go) {
    ++*lookups;
    go();
  });
  const auto opened = OpenAndWait(*net.port, net.peer, 60s);
  net.a.connectivity.HoldLookUpsAfterMissForTest({});
  ASSERT_TRUE(opened.has_value());
  ASSERT_FALSE(*opened);
  EXPECT_NE(opened->error().message.find("(the DHT holds nothing newer)"), std::string::npos)
      << opened->error().message;
  EXPECT_EQ(lookups->load(), 1) << "the lookup beside the reach";
  EXPECT_EQ(net.port->ReachesStartedForTest(), 1U) << "nothing newer: no reach more";
}

// A lone open (one asker, no other open to the peer) after B moved: A is dialled at B's old address, and its DHT holds
// B's old record there, found by a walk of its own (registered by no lookup). Nobody outside is heard (loopback), so
// the reach record takes nothing; the dial failed at a proved address all the same, and the lookup starts beside the
// reach. It reads the record held as dialled in effect (it names only what the dial tried), walks past it and finds
// B's new record, and the reach's next dial reaches B there (docs/DHT.md § 4.4). Without the walk past it, the lookup
// would answer nothing newer, and the open would fail.
TEST_F(MeshPortTest, ALoneOpenThatMissedWhereTheRecordHeldSaysWalksPastItAndReaches) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  net.port->SetReachDialBudgetMsForTest(2000);
  auto lookups = std::make_shared<std::atomic<int>>(0);
  net.a.connectivity.HoldLookUpsAfterMissForTest([lookups](const std::function<void()>& go) {
    ++*lookups;
    go();
  });
  AmpDhtProtocol* dht = MeshHostInternal::AmpDht(net.a.host);
  ASSERT_NE(dht, nullptr);
  const std::string old = "/ip4/127.0.0.1/udp/9/adp/2/p2p/" + net.peer;
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {old}));
  ASSERT_TRUE(DhtFinds(*dht, net.peer));
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 2000, 60, {net.b.LoopbackMultiaddr()}));
  ASSERT_TRUE(net.a.connectivity.Dial()->RegisterEndpoints(net.peer, {old}));
  ASSERT_TRUE(net.RegisteredAt(old));
  const auto opened = OpenAndWait(*net.port, net.peer, 60s);
  net.a.connectivity.HoldLookUpsAfterMissForTest({});
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_EQ(lookups->load(), 1) << "one lookup after the miss";
  EXPECT_EQ(net.port->ReachesStartedForTest(), 1U) << "the reach that dialled the old address reaches B";
  EXPECT_EQ(net.a.connectivity.Dial()->PreferredMultiaddr(net.peer), net.b.LoopbackMultiaddr());
}

// A lone open after B moved, at B's old address, proved, where nothing answers now; nobody outside is heard (loopback),
// so the record does not take the dial's silence. A dial that failed at a proved address starts the lookup beside the
// reach all the same (docs/DHT.md § 4.4): the walk finds B's new record, and the reach's next dial goes there. One
// reach and one lookup, well inside the reach's direct budget (12 s).
TEST_F(MeshPortTest, ALoneOpenWhoseDialAtAProvedAddressWentUnheardWalksBesideTheReach) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  auto lookups = std::make_shared<std::atomic<int>>(0);
  net.a.connectivity.HoldLookUpsAfterMissForTest([lookups](const std::function<void()>& go) {
    ++*lookups;
    go();
  });
  const std::string old = "/ip4/127.0.0.1/udp/9/adp/2/p2p/" + net.peer;
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 2000, 60, {net.b.LoopbackMultiaddr()}));
  ASSERT_TRUE(net.a.connectivity.Dial()->RegisterEndpoints(net.peer, {old}));
  ASSERT_TRUE(net.RegisteredAt(old));
  const auto started = std::chrono::steady_clock::now();
  const auto opened = OpenAndWait(*net.port, net.peer, 30s);
  const auto took = std::chrono::steady_clock::now() - started;
  net.a.connectivity.HoldLookUpsAfterMissForTest({});
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_LT(took, 12s) << "the dial's silence (8 s), the walk, and the next dial at the new address";
  EXPECT_EQ(lookups->load(), 1) << "the lookup beside the reach";
  EXPECT_EQ(net.port->ReachesStartedForTest(), 1U) << "the reach that dialled the old address reaches B";
  EXPECT_EQ(net.a.connectivity.Dial()->PreferredMultiaddr(net.peer), net.b.LoopbackMultiaddr());
  EXPECT_NE(net.a.connectivity.ReachFacts(net.peer).state, PeerReachState::Down) << "nothing taken against B";
}

// The lookup beside the reach that nobody answered (A's query peer S is known to it at an address where nothing
// answers) is handed back once: the reach goes on, every later failed dial of it starts nothing, and the lookup at the
// reach's end walks again (docs/DHT.md § 4.4). Two walks, each answered by nobody, and the open fails with the reach's
// failure. C answers as itself at B's proved address, at once on every dial: a miss the record takes, again and again.
TEST_F(MeshPortTest, ALookupBesideTheReachNobodyAnsweredIsHandedBackOnceAndTheReachsEndWalks) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start(/*a_hears_nobody=*/true));
  auto lookups = std::make_shared<std::atomic<int>>(0);
  net.a.connectivity.HoldLookUpsAfterMissForTest([lookups](const std::function<void()>& go) {
    ++*lookups;
    go();
  });
  ASSERT_TRUE(net.a.connectivity.Dial()->RegisterEndpoints(net.peer, {net.answered_by_c}));
  ASSERT_TRUE(net.RegisteredAt(net.answered_by_c));
  const auto opened = OpenAndWait(*net.port, net.peer, 60s);
  net.a.connectivity.HoldLookUpsAfterMissForTest({});
  ASSERT_TRUE(opened.has_value());
  ASSERT_FALSE(*opened);
  EXPECT_EQ(opened->error().message.find("not reached in time"), std::string::npos)
      << "the reach's own failure: " << opened->error().message;
  EXPECT_EQ(lookups->load(), 2) << "the early walk, handed back once, and the one at the reach's end";
  EXPECT_EQ(net.port->ReachesStartedForTest(), 1U) << "neither walk registered a record";
}

// B on this host's LAN, dialled there, and its newer record names no address on the LAN (a publisher leaves them out
// beside a public one; B's loopback address stands in for that here): the LAN address stays in the list beside the
// record's, first, and B is reached there (docs/PEER_REACH.md § 4.4).
TEST_F(MeshPortTest, ARecordNamingNoLanAddressKeepsTheLanAddressThePeerIsDialledAt) {
  const std::optional<std::string> lan = OwnLanHost();
  if (!lan) {
    GTEST_SKIP() << "this host has no private IPv4 address on a LAN";
  }
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  const std::string on_lan = AtHost(*lan, net.b.LoopbackMultiaddr());
  ASSERT_TRUE(net.a.connectivity.Dial()->RegisterEndpoints(net.peer, {on_lan}));
  ASSERT_TRUE(net.RegisteredAt(on_lan));
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.b.LoopbackMultiaddr()}));
  auto answers = std::make_shared<FoundAnswers>();
  net.a.connectivity.LookUpPeerAfterMiss(
      net.peer, [answers](MeshConnectivity::PeerLookUp found) { answers->Fn()(std::move(found)); });
  const auto found = answers->Wait(10s);
  ASSERT_TRUE(found.has_value());
  ASSERT_TRUE(found->known) << "registered";
  EXPECT_EQ(net.a.connectivity.Dial()->PreferredMultiaddr(net.peer), on_lan) << "kept, and first";
  const auto opened = OpenAndWait(*net.port, net.peer, 10s);
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_EQ(net.a.connectivity.Dial()->PreferredMultiaddr(net.peer), on_lan);
}

// The same keep through the test seam, on every host: this host's LAN named as 10.255.254.1, B registered at
// 10.255.254.2 (nobody there), and B's record naming its loopback address alone; the LAN address stays, first.
TEST_F(MeshPortTest, ARecordNamingNoLanAddressKeepsTheLanAddressTheSeamNames) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  net.a.connectivity.SetLanIpv4HostsForTest(std::vector<std::string>{"10.255.254.1"});
  const std::string on_lan = AtHost("10.255.254.2", net.b.LoopbackMultiaddr());
  ASSERT_TRUE(net.a.connectivity.Dial()->RegisterEndpoints(net.peer, {on_lan}));
  ASSERT_TRUE(net.RegisteredAt(on_lan));
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.b.LoopbackMultiaddr()}));
  auto answers = std::make_shared<FoundAnswers>();
  net.a.connectivity.LookUpPeerAfterMiss(
      net.peer, [answers](MeshConnectivity::PeerLookUp found) { answers->Fn()(std::move(found)); });
  const auto found = answers->Wait(10s);
  ASSERT_TRUE(found.has_value());
  ASSERT_TRUE(found->known) << "registered";
  EXPECT_EQ(net.a.connectivity.Dial()->PreferredMultiaddr(net.peer), on_lan) << "kept, and first";
  EXPECT_EQ(net.a.connectivity.Dial()->HeldMultiaddr(net.peer), on_lan);
}

// A private address off this host's LAN is not kept beside a record that names no LAN address: there it can be another
// host (docs/PEER_REACH.md § 4.4). B is dialled at one, and its record's address takes its place.
TEST_F(MeshPortTest, ARecordNamingNoLanAddressKeepsNoPrivateAddressOffTheLan) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  const std::string elsewhere = "/ip4/10.255.255.254/udp/9/adp/2/p2p/" + net.peer;
  if (OnOurLan(elsewhere, CollectAmpDialLocalContext())) {
    GTEST_SKIP() << "this host is on 10.255.255.0/24";
  }
  ASSERT_TRUE(net.a.connectivity.Dial()->RegisterEndpoints(net.peer, {elsewhere}));
  ASSERT_TRUE(net.RegisteredAt(elsewhere));
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.b.LoopbackMultiaddr()}));
  auto answers = std::make_shared<FoundAnswers>();
  net.a.connectivity.LookUpPeerAfterMiss(
      net.peer, [answers](MeshConnectivity::PeerLookUp found) { answers->Fn()(std::move(found)); });
  const auto found = answers->Wait(10s);
  ASSERT_TRUE(found.has_value());
  ASSERT_TRUE(found->known);
  EXPECT_EQ(net.a.connectivity.Dial()->PreferredMultiaddr(net.peer), net.b.LoopbackMultiaddr())
      << "not kept (a private address ranks before a loopback one: kept, it would stay first)";
}

// B dialled at an address on this host's LAN that it has left (nothing answers there), and its newer record names no
// LAN address: the address is kept, but the dial under way to it is cut by what the record names, and the fresh dial
// tries it only for Amp's attempt time for an address with others after it (800 ms) before the record's. B is reached
// in about a second, not after the cut dial's whole time (8 s) (docs/PEER_REACH.md § 4.4).
TEST_F(MeshPortTest, APeerThatLeftTheLanIsReachedAtItsRecordsAddressInAboutASecond) {
  const std::optional<std::string> lan = OwnLanHost();
  if (!lan) {
    GTEST_SKIP() << "this host has no private IPv4 address on a LAN";
  }
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  const std::string left = "/ip4/" + *lan + "/udp/9/adp/2/p2p/" + net.peer;
  ASSERT_TRUE(net.a.connectivity.Dial()->RegisterEndpoints(net.peer, {left}));
  ASSERT_TRUE(net.RegisteredAt(left));
  auto result = std::make_shared<std::promise<pp::amp::LinkRoe>>();
  auto cut = result->get_future();
  pp::mesh::test::EnsureAssociation(net.a.host, net.peer,
                                    [result](pp::amp::LinkRoe r) { result->set_value(std::move(r)); });
  std::this_thread::sleep_for(200ms); // the dial is under way
  ASSERT_EQ(cut.wait_for(0ms), std::future_status::timeout);
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.b.LoopbackMultiaddr()}));
  const auto asked = std::chrono::steady_clock::now();
  auto answers = std::make_shared<FoundAnswers>();
  net.a.connectivity.LookUpPeerAfterMiss(
      net.peer, [answers](MeshConnectivity::PeerLookUp found) { answers->Fn()(std::move(found)); });
  const auto found = answers->Wait(10s);
  ASSERT_TRUE(found.has_value());
  ASSERT_TRUE(found->known);
  ASSERT_EQ(cut.wait_for(3s), std::future_status::ready) << "cut: the record does not name the address";
  EXPECT_EQ(cut.get().error().message, "amp link: dial aborted");
  const auto until = std::chrono::steady_clock::now() + 5s;
  while (!net.a.connectivity.Dial()->IsConnected(net.peer) && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(20ms);
  }
  const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - asked);
  ASSERT_TRUE(net.a.connectivity.Dial()->IsConnected(net.peer));
  RecordProperty("reached_ms", std::to_string(took.count()));
  EXPECT_LT(took, 3s) << "the kept address tried briefly, then the record's: " << took.count() << " ms";
  EXPECT_EQ(net.a.connectivity.Dial()->PreferredMultiaddr(net.peer), net.b.LoopbackMultiaddr()) << "where it won";
}

// Only this host's own completed dial, or its user's word, proves an address (docs/DHT.md § 6): a record the DHT
// found is another peer's word, registered unproved, so a failed dial to it tried no proved address. The same address
// given by the host's user is proved.
TEST_F(MeshPortTest, AnAddressTheDhtFoundIsUnprovedAndOneTheHostIsGivenIsProved) {
  struct Tried {
    std::mutex mu;
    std::vector<std::vector<std::string>> lists;
  };
  auto tried = std::make_shared<Tried>(); // the listener lives as long as A's Amp stack
  Node s;
  Node a;
  Node b;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  ConfigureDht(s, {}, true);
  ASSERT_TRUE(b.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(b, {s.host.LocalPeerId()}, true);
  ASSERT_TRUE(a.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ConfigureDht(a, {s.host.LocalPeerId()}, false);
  ASSERT_TRUE(WaitHeld(s, b.host.LocalPeerId()));
  const std::string peer = b.host.LocalPeerId();
  const std::string b_addr = b.LoopbackMultiaddr();
  b.Stop();
  a.host.RunOnLane([&a, tried, peer]() {
    (void)MeshHostInternal::Amp(a.host)->Runtime().AddLinkEventListener([tried, peer](const pp::amp::LinkEvent& e) {
      if (e.kind == pp::amp::LinkEvent::Kind::DialFailed && (e.peer_id == peer || e.dial_key == peer)) {
        std::lock_guard lock(tried->mu);
        tried->lists.push_back(e.proved_addresses_tried);
      }
    });
  });
  const auto failed_dials = [tried]() {
    std::lock_guard lock(tried->mu);
    return tried->lists;
  };
  const auto dial_fails = [&a, &peer, &failed_dials](const size_t count) {
    auto chat = MeshHostInternal::ChatDeps(a.host);
    if (!chat) {
      return false;
    }
    chat->links.EnsureAssociation(peer, [](auto) {});
    for (int i = 0; i < 400 && failed_dials().size() < count; ++i) {
      std::this_thread::sleep_for(100ms); // the dial's candidates time out
    }
    return failed_dials().size() >= count;
  };

  std::promise<bool> known;
  a.connectivity.LookUpPeer(peer, [&known](bool k) { known.set_value(k); });
  ASSERT_TRUE(known.get_future().get()) << "the record S holds";
  ASSERT_TRUE(dial_fails(1));
  EXPECT_TRUE(failed_dials()[0].empty()) << "the found record's address is unproved";

  std::promise<std::string> registered;
  a.connectivity.RegisterPeerListenMultiaddrs(peer, {b_addr},
                                              [&registered](const std::string& id) { registered.set_value(id); });
  ASSERT_EQ(registered.get_future().get(), peer);
  ASSERT_TRUE(dial_fails(2));
  EXPECT_EQ(failed_dials()[1], std::vector<std::string>{b_addr}) << "given by the host's user: proved";
}

// A lookup through a helper (docs/DHT.md § 8.4) answers the helper's PeerId beside `known`, though `helpers` names it
// by a dial key of its own; a relay's key is its PeerId, so that is what Lower ranks. Under Lower the open still
// reaches the peer: the helper is only moved in the circuit's walk, never dropped.
TEST_F(MeshPortTest, ALookupThroughAHelperAnswersTheHelpersPeerId) {
  auto served = std::make_shared<Served>();
  Node s; // takes part and helps
  Node a; // looks up through S alone
  Node b;
  Node c;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  ASSERT_TRUE(c.Start());
  ConfigureDht(s, {}, true, [](AmpDhtProtocolConfig& config) { config.help = true; });
  for (Node* node : {&b, &c}) {
    ASSERT_TRUE(node->host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
    ConfigureDht(*node, {s.host.LocalPeerId()}, true);
  }
  ASSERT_TRUE(WaitHeld(s, b.host.LocalPeerId()));
  ASSERT_TRUE(WaitHeld(s, c.host.LocalPeerId()));
  ASSERT_TRUE(a.host.RegisterEndpoint("the-helper", s.LoopbackMultiaddr()));
  ConfigureDht(a, {}, false, [&](AmpDhtProtocolConfig& config) {
    config.lookup = DhtLookupMode::Helped;
    config.helpers = {"the-helper"};
  });

  FoundAnswers found;
  a.connectivity.LookUpPeerFound(c.host.LocalPeerId(), found.Fn());
  const auto answer = found.Wait(30s);
  ASSERT_TRUE(answer.has_value());
  EXPECT_TRUE(answer->known);
  EXPECT_FALSE(answer->not_looked);
  EXPECT_EQ(answer->helper, s.host.LocalPeerId());
  EXPECT_TRUE(a.connectivity.Dial()->IsDialable(c.host.LocalPeerId()));

  auto server = b.connectivity.Port(kEcho, kCall);
  ASSERT_NE(server, nullptr);
  ASSERT_TRUE(server->Serve(served->Inbound(served)));
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  MeshHopPolicy lower;
  lower.helper_as_carrier = MeshHelperAsCarrier::Lower;
  a.connectivity.SetHopPolicy(lower);
  const auto opened = OpenAndWait(*port, b.host.LocalPeerId(), 30s);
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_EQ(served->WaitFor(1, 5s), 1u);
  auto session = opened->value().channel.session;
  a.host.RunOnLane([&session]() { session.reset(); });
}

/** The mesh's own circuit reach, with what each reach's circuit step is handed kept (and that step answered missed). */
class HintsSeen final : public ICircuitHopReach {
public:
  explicit HintsSeen(ICircuitHopReach& inner) : inner_(inner) {}

  CircuitReachRoe TryEnsureHopReachable(const std::string& hop_peer_id) override {
    return inner_.TryEnsureHopReachable(hop_peer_id);
  }
  CircuitReachRoe TryEnsurePeerReachable(const std::string& peer_key) override {
    return inner_.TryEnsurePeerReachable(peer_key);
  }
  void TryEnsurePeerReachableWithAsync(const std::string& /*peer_key*/, CircuitReachDone on_done,
                                       bool /*allow_circuit*/, CircuitReachHints hints) override {
    Keep(std::move(hints), std::move(on_done));
  }
  void TryEnsureCircuitOnlyWithAsync(const std::string& /*peer_key*/, CircuitReachDone on_done,
                                     CircuitReachHints hints) override {
    Keep(std::move(hints), std::move(on_done));
  }

  std::vector<CircuitReachHints> Seen() {
    std::lock_guard lock(mu_);
    return seen_;
  }

private:
  void Keep(CircuitReachHints hints, CircuitReachDone on_done) {
    {
      std::lock_guard lock(mu_);
      seen_.push_back(std::move(hints));
    }
    on_done(CircuitReachFailure::Of(CircuitReachErr::NoRelays, "the test's circuit misses"));
  }

  ICircuitHopReach& inner_;
  std::mutex mu_;
  std::vector<CircuitReachHints> seen_;
};

// Lower (docs/DHT.md § 8.4): the reach after an open's own lookup carries the helper that found the peer as the relay
// to walk last in its band; Same carries none. C is known by its relays alone (a record naming S, stored at S by hand),
// so its reach goes to the circuit step at once, which sees what the port handed it.
TEST_F(MeshPortTest, UnderLowerTheReachAfterTheLookupWalksTheHelperLastInItsBand) {
  Node s; // holds C's record, and helps
  Node a; // looks up through S alone
  Node c;
  ASSERT_TRUE(s.Start());
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(c.Start());
  ConfigureDht(s, {}, true, [](AmpDhtProtocolConfig& config) { config.help = true; });
  ASSERT_TRUE(c.host.RegisterEndpoint(s.host.LocalPeerId(), s.LoopbackMultiaddr()));
  ASSERT_TRUE(a.host.RegisterEndpoint("the-helper", s.LoopbackMultiaddr()));
  ConfigureDht(a, {}, false, [&](AmpDhtProtocolConfig& config) {
    config.lookup = DhtLookupMode::Helped;
    config.helpers = {"the-helper"};
  });

  PeerRoutingRecord record;
  record.peer_id = c.host.LocalPeerId();
  record.seq = 1;
  record.ttl_seconds = 3600;
  record.issued_at = static_cast<int64_t>(std::time(nullptr));
  SetPeerRoutingRecordRelays(record, {s.host.LocalPeerId()});
  auto signed_record = SignPeerRoutingRecord(record, c.secret_key);
  ASSERT_TRUE(static_cast<bool>(signed_record)) << signed_record.error().message;
  common::Object store;
  store.set("op", "store");
  store.set("req_id", "v3");
  store.set("version", int64_t{1});
  store.set("record", PeerRoutingRecordToObject(*signed_record));
  const test::RawJsonReplies replies = test::RawJsonExchangeOnLane(
      MeshHostInternal::Amp(c.host)->Runtime(), s.host.LocalPeerId(), kDhtProtocolId, {common::DumpJson(store)});
  ASSERT_EQ(replies.frames.size(), 1u) << "opened=" << replies.opened;
  ASSERT_NE(replies.frames[0].find("store_result"), std::string::npos) << replies.frames[0];

  ICircuitHopReach* own = a.connectivity.CircuitReach();
  ASSERT_NE(own, nullptr);
  HintsSeen seen(*own);
  a.connectivity.BindTestPath(a.connectivity.Dial(), &seen);
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);

  MeshHopPolicy lower;
  lower.helper_as_carrier = MeshHelperAsCarrier::Lower;
  a.connectivity.SetHopPolicy(lower);
  const auto missed = OpenAndWait(*port, c.host.LocalPeerId(), 3s);
  ASSERT_TRUE(missed.has_value());
  EXPECT_FALSE(*missed) << "the test's circuit misses";
  std::vector<CircuitReachHints> hints = seen.Seen();
  ASSERT_FALSE(hints.empty()) << "the reach went to its circuit step";
  for (const CircuitReachHints& hint : hints) {
    EXPECT_EQ(hint.advertised_relays, std::vector<std::string>{s.host.LocalPeerId()}) << "C's record names S";
    EXPECT_EQ(hint.last_in_band, s.host.LocalPeerId()) << "the helper, by its PeerId";
  }

  // Still Lower, the next open has C's record: no lookup before its reach, so that reach ranks nothing and walks the
  // helper in its usual place (only a lookup after its miss would rank it again).
  size_t before = hints.size();
  const auto next = OpenAndWait(*port, c.host.LocalPeerId(), 3s);
  ASSERT_TRUE(next.has_value());
  EXPECT_FALSE(*next);
  hints = seen.Seen();
  ASSERT_GT(hints.size(), before);
  EXPECT_TRUE(hints[before].last_in_band.empty()) << "the next open's first reach carries no helper";
  EXPECT_EQ(hints[before].advertised_relays, std::vector<std::string>{s.host.LocalPeerId()});

  // Same: the next open's reaches carry no helper, its lookup after the miss included.
  a.connectivity.SetHopPolicy(MeshHopPolicy{});
  before = hints.size();
  const auto again = OpenAndWait(*port, c.host.LocalPeerId(), 3s);
  ASSERT_TRUE(again.has_value());
  EXPECT_FALSE(*again);
  hints = seen.Seen();
  ASSERT_GT(hints.size(), before);
  for (size_t i = before; i < hints.size(); ++i) {
    EXPECT_TRUE(hints[i].last_in_band.empty());
  }
  port.reset();
  a.connectivity.BindTestPath(nullptr, nullptr);
}

// So are a punch, a registration and a reach (v12.0.1): posted to the lane of a mesh that has stopped (the product's
// order: invalidate, stop, then reset), they would never run; ResetAfterMeshStop answers each once, and Clear does not
// answer them again.
TEST_F(MeshPortTest, CallsPostedToAStoppedMeshAreAnsweredOnceAtItsReset) {
  Node a;
  ASSERT_TRUE(a.Start());
  a.connectivity.InvalidateAsyncOps();
  a.host.AbortInflightCircuitRequests();
  a.host.Stop();

  std::mutex mu;
  std::vector<std::string> registered;
  std::vector<Roe<void>> punched;
  std::vector<CircuitReachRoe> reached;
  a.connectivity.RegisterPeerListenMultiaddrs("account:someone",
                                              {"/ip4/127.0.0.1/udp/9/adp/2/p2p/12D3KooWNobodyForTheAnswersTest"},
                                              [&](const std::string& peer_id) {
                                                std::lock_guard lock(mu);
                                                registered.push_back(peer_id);
                                              });
  a.connectivity.SignalingPunchBurstAsync({"/ip4/127.0.0.1/udp/9"}, 100, [&](Roe<void> punch) {
    std::lock_guard lock(mu);
    punched.push_back(std::move(punch));
  });
  a.connectivity.TryEnsurePeerReachableAsync("12D3KooWNobodyForTheAnswersTest", [&](CircuitReachRoe reach) {
    std::lock_guard lock(mu);
    reached.push_back(std::move(reach));
  });

  a.connectivity.ResetAfterMeshStop();
  {
    std::lock_guard lock(mu);
    ASSERT_EQ(registered.size(), 1u);
    EXPECT_EQ(registered.front(), "") << "nothing dialable registered";
    ASSERT_EQ(punched.size(), 1u);
    EXPECT_FALSE(punched.front());
    ASSERT_EQ(reached.size(), 1u);
    EXPECT_FALSE(reached.front());
  }
  a.connectivity.Clear();
  std::lock_guard lock(mu);
  EXPECT_EQ(registered.size(), 1u) << "never answered twice";
  EXPECT_EQ(punched.size(), 1u);
  EXPECT_EQ(reached.size(), 1u);
}

// The listen book is what peers said, for ranking: a key that leaves a full book keeps its dial endpoints.
TEST_F(MeshPortTest, AKeyLeavingTheListenBookKeepsItsDialEndpoints) {
  Node a;
  Node b;
  ASSERT_TRUE(a.Start());
  ASSERT_TRUE(b.Start());
  const std::string b_addr = b.LoopbackMultiaddr();
  const auto key = [](size_t i) { return "account:" + std::to_string(i); };
  constexpr size_t kKeys = MeshConnectivity::kMaxListenBookKeys;
  for (size_t i = 0; i <= kKeys; ++i) { // one past a full book: key 0 leaves it
    std::promise<std::string> registered;
    a.connectivity.RegisterPeerListenMultiaddrs(key(i), {b_addr},
                                                [&registered](const std::string& id) { registered.set_value(id); });
    ASSERT_EQ(registered.get_future().get(), b.host.LocalPeerId());
  }
  const auto book = a.connectivity.PeerListenBook();
  ASSERT_FALSE(book->contains(key(0))) << "the oldest key left the book";
  ASSERT_TRUE(book->contains(key(kKeys)));
  EXPECT_EQ(a.connectivity.Dial()->PreferredMultiaddr(key(0)), b_addr) << "its dial endpoints stay";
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

// BookBehind on the registry a product reaches through, over Amp's dial book: the address goes after what the key
// holds, and the booking's end takes back what it added (docs/PEER_REACH.md § 4.2c).
TEST_F(MeshPortTest, ABookingBehindGoesAfterWhatTheKeyHoldsAndItsEndTakesItBack) {
  Node a;
  ASSERT_TRUE(a.Start());
  IDialRegistry* dial = a.connectivity.Dial();
  ASSERT_NE(dial, nullptr);
  const std::string held_peer = "12D3KooWHeldPeerForTheMeshPortTest";
  const std::string held = "/ip4/203.0.113.8/udp/9/adp/2/p2p/" + held_peer;
  const std::string behind = "/ip4/203.0.113.9/udp/9/adp/2/p2p/" + held_peer;
  ASSERT_TRUE(dial->RegisterEndpoint(held_peer, held));
  const auto preferred_is = [&](const std::string& peer, const std::optional<std::string>& want) {
    for (int i = 0; i < 40 && dial->PreferredMultiaddr(peer) != want; ++i) {
      std::this_thread::sleep_for(50ms);
    }
    return dial->PreferredMultiaddr(peer) == want;
  };
  ASSERT_TRUE(preferred_is(held_peer, held));
  auto booked = dial->BookBehind(held_peer, behind, 30s);
  ASSERT_TRUE(booked) << booked.error().message;
  std::this_thread::sleep_for(200ms);
  EXPECT_TRUE(preferred_is(held_peer, held)) << "the key's first address stays first";

  const std::string new_peer = "12D3KooWNewPeerForTheMeshPortTest";
  const std::string only = "/ip4/203.0.113.10/udp/9/adp/2/p2p/" + new_peer;
  auto alone = dial->BookBehind(new_peer, only, 30s);
  ASSERT_TRUE(alone) << alone.error().message;
  EXPECT_TRUE(preferred_is(new_peer, only)) << "a peer the book did not hold is booked at this address alone";
  alone->End();
  EXPECT_TRUE(preferred_is(new_peer, std::nullopt)) << "its end lets the peer go";
  booked->End();
  EXPECT_TRUE(preferred_is(held_peer, held));
}

// Taking back a peer's only address lets it go with its backoff: booked again right after a failed dial to its last
// booking, the peer is dialled at once. BookBehind's own bounds limit how often that can happen.
TEST_F(MeshPortTest, APeerBookedAgainRightAfterItsBookingsDialFailedIsDialledAtOnce) {
  Node a;
  ASSERT_TRUE(a.Start());
  IDialRegistry* dial = a.connectivity.Dial();
  ASSERT_NE(dial, nullptr);
  const std::string peer = "12D3KooWSilentBookedPeerForTheMeshPortTest";
  const std::string address = "/ip4/203.0.113.11/udp/9/adp/2/p2p/" + peer; // answers nothing
  const auto dial_once = [&](const std::chrono::milliseconds wait) -> std::optional<DialRoe> {
    auto answer = std::make_shared<std::promise<DialRoe>>();
    dial->EnsureAssociation(peer, PeerReachRole::ThirdParty, [answer](DialRoe r) { answer->set_value(std::move(r)); });
    auto future = answer->get_future();
    if (future.wait_for(wait) != std::future_status::ready) {
      return std::nullopt;
    }
    return future.get();
  };

  auto first = dial->BookBehind(peer, address, 60s);
  ASSERT_TRUE(first) << first.error().message;
  const auto failed = dial_once(20s);
  ASSERT_TRUE(failed.has_value()) << "the dial ran past its budget";
  ASSERT_FALSE(*failed);
  ASSERT_NE(failed->error().GetCode(), DialErr::DialInBackoff) << failed->error().message;
  const auto held_back = dial_once(2s);
  ASSERT_TRUE(held_back.has_value());
  ASSERT_FALSE(*held_back);
  EXPECT_EQ(held_back->error().GetCode(), DialErr::DialInBackoff) << "the failed dial armed the backoff";

  first->End();
  auto again = dial->BookBehind(peer, address, 60s);
  ASSERT_TRUE(again) << again.error().message;
  const auto redialled = dial_once(300ms);
  EXPECT_FALSE(redialled.has_value() && !*redialled && redialled->error().GetCode() == DialErr::DialInBackoff)
      << "booked again, the peer is dialled at once";
  dial->AbortInflightDial(peer);
  again->End();
}

// A reset of the dial registry with the transport running ends its open bookings: what each added goes from the book.
TEST_F(MeshPortTest, AResetOfTheDialRegistryTakesBackWhatItsBookingsAdded) {
  Node a;
  ASSERT_TRUE(a.Start());
  IDialRegistry* dial = a.connectivity.Dial();
  ASSERT_NE(dial, nullptr);
  const std::string peer = "12D3KooWResetBookedPeerForTheMeshPortTest";
  const std::string only = "/ip4/203.0.113.12/udp/9/adp/2/p2p/" + peer;
  const auto preferred_is = [&](const std::optional<std::string>& want) {
    for (int i = 0; i < 40 && a.connectivity.Dial()->PreferredMultiaddr(peer) != want; ++i) {
      std::this_thread::sleep_for(50ms);
    }
    return a.connectivity.Dial()->PreferredMultiaddr(peer) == want;
  };
  auto booked = dial->BookBehind(peer, only, 30s);
  ASSERT_TRUE(booked) << booked.error().message;
  ASSERT_TRUE(preferred_is(only));
  a.connectivity.ResetDialRegistry();
  a.connectivity.Wire();
  ASSERT_NE(a.connectivity.Dial(), nullptr);
  EXPECT_TRUE(preferred_is(std::nullopt)) << "the booking's address is taken back at the reset";
  booked->End(); // its handle outlives the registry: nothing more
  EXPECT_TRUE(preferred_is(std::nullopt));
}

/** Amp's AppendEndpoint of `multiaddr` for `peer` on A's lane: true when it added it (the book did not hold it). */
bool AppendedOnLane(Node& node, const std::string& peer, const std::string& multiaddr) {
  bool added = false;
  node.host.RunOnLane(
      [&] { added = MeshHostInternal::Amp(node.host)->Runtime().AppendEndpoint(peer, multiaddr).valueOr(false); });
  return added;
}

// A list registration of the peer's own addresses during an open booking goes ahead of the booked address, which stays
// behind it, still booked, until its booking's end takes it back (Amp v10.4; docs/PEER_REACH.md § 4.2c).
TEST_F(MeshPortTest, AListRegisteredDuringABookingGoesAheadOfTheBookedAddress) {
  Node a;
  ASSERT_TRUE(a.Start());
  IDialRegistry* dial = a.connectivity.Dial();
  ASSERT_NE(dial, nullptr);
  const std::string peer = "12D3KooWListDuringABookingForTheMeshPortTest";
  const std::string booked_at = "/ip4/203.0.113.17/udp/9/adp/2/p2p/" + peer;
  const std::string own = "/ip4/203.0.113.18/udp/9/adp/2/p2p/" + peer;
  const auto held_is = [&](const std::optional<std::string>& want) {
    for (int i = 0; i < 40 && dial->HeldMultiaddr(peer) != want; ++i) {
      std::this_thread::sleep_for(50ms);
    }
    return dial->HeldMultiaddr(peer) == want;
  };
  auto booked = dial->BookBehind(peer, booked_at, 30s);
  ASSERT_TRUE(booked) << booked.error().message;
  for (int i = 0; i < 40 && dial->PreferredMultiaddr(peer) != booked_at; ++i) {
    std::this_thread::sleep_for(50ms);
  }
  ASSERT_EQ(dial->PreferredMultiaddr(peer), booked_at);
  ASSERT_TRUE(dial->RegisterEndpoints(peer, {own}));
  ASSERT_TRUE(held_is(own));
  EXPECT_EQ(dial->PreferredMultiaddr(peer), own) << "the list first";
  EXPECT_FALSE(AppendedOnLane(a, peer, booked_at)) << "the booked address stays behind the list";
  booked->End();
  std::this_thread::sleep_for(200ms);
  EXPECT_TRUE(held_is(own)) << "its end takes back nothing of the list's";
  EXPECT_TRUE(AppendedOnLane(a, peer, booked_at)) << "taken back at its booking's end";
}

// A single registration during an open booking puts its address first and leaves the booked one behind it; the
// booking's end takes the booked one back.
TEST_F(MeshPortTest, ARegistrationDuringABookingLeavesTheBookedAddressBehindIt) {
  Node a;
  ASSERT_TRUE(a.Start());
  IDialRegistry* dial = a.connectivity.Dial();
  ASSERT_NE(dial, nullptr);
  const std::string peer = "12D3KooWOneDuringABookingForTheMeshPortTest";
  const std::string booked_at = "/ip4/203.0.113.19/udp/9/adp/2/p2p/" + peer;
  const std::string own = "/ip4/203.0.113.20/udp/9/adp/2/p2p/" + peer;
  auto booked = dial->BookBehind(peer, booked_at, 30s);
  ASSERT_TRUE(booked) << booked.error().message;
  for (int i = 0; i < 40 && dial->PreferredMultiaddr(peer) != booked_at; ++i) {
    std::this_thread::sleep_for(50ms);
  }
  ASSERT_EQ(dial->PreferredMultiaddr(peer), booked_at);
  ASSERT_TRUE(dial->RegisterEndpoint(peer, own));
  for (int i = 0; i < 40 && dial->HeldMultiaddr(peer) != own; ++i) {
    std::this_thread::sleep_for(50ms);
  }
  ASSERT_EQ(dial->HeldMultiaddr(peer), own);
  EXPECT_FALSE(AppendedOnLane(a, peer, booked_at)) << "the booked address is behind the registered one";
  booked->End();
  bool taken_back = false;
  for (int i = 0; i < 40 && !taken_back; ++i) {
    std::this_thread::sleep_for(50ms);
    a.host.RunOnLane([&] {
      // RemoveEndpoint answers false once the booking's end took it back (nothing appended is left there).
      taken_back = !MeshHostInternal::Amp(a.host)->Runtime().RemoveEndpoint(peer, booked_at);
    });
  }
  EXPECT_TRUE(taken_back) << "the booking's end took it back";
  EXPECT_EQ(dial->HeldMultiaddr(peer), own);
}

// A peer booked alone (BookBehind) has an address a dial tries, and none of its own: the registry's reads of the key's
// own address, and the port's, pass over the booked one; a registration of it makes it the key's own (v16.37).
TEST_F(MeshPortTest, APeerBookedAloneHasNoAddressOfItsOwnUntilOneIsRegistered) {
  Node a;
  ASSERT_TRUE(a.Start());
  IDialRegistry* dial = a.connectivity.Dial();
  ASSERT_NE(dial, nullptr);
  auto port = a.connectivity.Port(kEcho, kCall);
  ASSERT_NE(port, nullptr);
  const std::string peer = "12D3KooWBookedAlonePeerForTheMeshPortTest";
  const std::string only = "/ip4/203.0.113.13/udp/9/adp/2/p2p/" + peer;
  auto booked = dial->BookBehind(peer, only, 30s);
  ASSERT_TRUE(booked) << booked.error().message;
  for (int i = 0; i < 40 && dial->PreferredMultiaddr(peer) != only; ++i) {
    std::this_thread::sleep_for(50ms);
  }
  ASSERT_EQ(dial->PreferredMultiaddr(peer), only) << "a dial tries it";
  EXPECT_TRUE(dial->IsDialable(peer));
  EXPECT_EQ(dial->HeldMultiaddr(peer), std::nullopt);
  EXPECT_FALSE(dial->IsDialableByOwnAddress(peer));
  EXPECT_EQ(port->HeldMultiaddr(peer), std::nullopt);
  EXPECT_EQ(port->PreferredMultiaddr(peer), only);

  ASSERT_TRUE(a.host.RegisterEndpoint(peer, only));
  EXPECT_EQ(dial->HeldMultiaddr(peer), only) << "registered: the key's own, before the book has it";
  EXPECT_TRUE(dial->IsDialableByOwnAddress(peer));
  for (int i = 0; i < 40 && port->HeldMultiaddr(peer) != only; ++i) {
    std::this_thread::sleep_for(50ms);
  }
  EXPECT_EQ(port->HeldMultiaddr(peer), only);
  booked->End();
  std::this_thread::sleep_for(2100ms); // past the 2 s a registration is read before the book has it
  EXPECT_EQ(dial->HeldMultiaddr(peer), only) << "its end takes back nothing it did not add";
  EXPECT_TRUE(dial->IsDialableByOwnAddress(peer)) << "read from the book";
}

// A peer booked alone is looked up: LookUpPeer walks for it, and its record's address is the key's own then.
TEST_F(MeshPortTest, LookUpPeerWalksForAPeerBookedAlone) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.b.LoopbackMultiaddr()}));
  const std::string booked_at = "/ip4/203.0.113.14/udp/9/adp/2/p2p/" + net.peer;
  auto booked = net.a.connectivity.Dial()->BookBehind(net.peer, booked_at, 30s);
  ASSERT_TRUE(booked) << booked.error().message;
  ASSERT_TRUE(net.RegisteredAt(booked_at));
  const DhtOpsStats before = MeshHostInternal::AmpDht(net.a.host)->Stats();
  auto found = std::make_shared<std::promise<bool>>();
  net.a.connectivity.LookUpPeer(net.peer, [found](bool known) { found->set_value(known); });
  auto known = found->get_future();
  ASSERT_EQ(known.wait_for(10s), std::future_status::ready);
  EXPECT_TRUE(known.get());
  EXPECT_EQ(MeshHostInternal::AmpDht(net.a.host)->Stats().find_peer_issued, before.find_peer_issued + 1) << "walked";
  EXPECT_EQ(net.a.connectivity.Dial()->HeldMultiaddr(net.peer), net.b.LoopbackMultiaddr());
  booked->End();
}

// An open toward a peer booked alone dials the booked address at once (MeshDhtLookup::Early, the default), and looks
// the peer up beside its reach (docs/PEER_REACH.md § 4.2c): the reach has started, and no lookup was asked before it,
// while the lookup beside it is held.
TEST_F(MeshPortTest, AnOpenTowardAPeerBookedAloneDialsTheBookedAddressAtOnce) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.b.LoopbackMultiaddr()}));
  const std::string booked_at = "/ip4/203.0.113.15/udp/9/adp/2/p2p/" + net.peer; // answers nothing
  auto booked = net.a.connectivity.Dial()->BookBehind(net.peer, booked_at, 60s);
  ASSERT_TRUE(booked) << booked.error().message;
  ASSERT_TRUE(net.RegisteredAt(booked_at));
  auto held = std::make_shared<std::promise<std::function<void()>>>();
  net.a.connectivity.HoldLookUpsAfterMissForTest(
      [held](const std::function<void()>& go) { held->set_value(go); }); // once: a second would throw
  const DhtOpsStats before = MeshHostInternal::AmpDht(net.a.host)->Stats();
  auto opened = std::async(std::launch::async, [&net]() { return OpenAndWait(*net.port, net.peer, 30s); });
  auto go = held->get_future();
  ASSERT_EQ(go.wait_for(10s), std::future_status::ready) << "a lookup beside the reach";
  EXPECT_EQ(net.port->ReachesStartedForTest(), 1U) << "the reach started before the lookup answered";
  EXPECT_EQ(MeshHostInternal::AmpDht(net.a.host)->Stats().find_peer_issued, before.find_peer_issued)
      << "no lookup before the reach";
  go.get()();
  const auto result = opened.get();
  net.a.connectivity.HoldLookUpsAfterMissForTest({});
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(*result) << result->error().message;
  auto session = result->value().channel.session;
  net.a.host.RunOnLane([&session]() { session.reset(); });
  booked->End();
}

// A peer with no address at all, booked or its own, is looked up before the reach (MeshDhtLookup::Early): no lookup
// beside or after a reach, and one reach, at the record's address.
TEST_F(MeshPortTest, AnOpenTowardAPeerWithNoAddressLooksItUpBeforeTheReach) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.b.LoopbackMultiaddr()}));
  ASSERT_FALSE(net.a.connectivity.Dial()->IsDialable(net.peer));
  auto after_a_miss = std::make_shared<std::atomic<int>>(0);
  net.a.connectivity.HoldLookUpsAfterMissForTest([after_a_miss](const std::function<void()>& go) {
    ++*after_a_miss;
    go();
  });
  const DhtOpsStats before = MeshHostInternal::AmpDht(net.a.host)->Stats();
  const auto opened = OpenAndWait(*net.port, net.peer, 30s);
  net.a.connectivity.HoldLookUpsAfterMissForTest({});
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_EQ(MeshHostInternal::AmpDht(net.a.host)->Stats().find_peer_issued, before.find_peer_issued + 1) << "one walk";
  EXPECT_EQ(after_a_miss->load(), 0) << "looked up before the reach, not after a miss";
  EXPECT_EQ(net.port->ReachesStartedForTest(), 1U);
  auto session = opened->value().channel.session;
  net.a.host.RunOnLane([&session]() { session.reset(); });
}

// The lookup beside the reach to a peer booked alone finds its record: the dial at the booked address (where nothing
// answers) is cut, and the reach's next dial reaches B where the record says, inside the one reach, well before the
// booked dial's silence (8 s) ends (docs/PEER_REACH.md § 4.2c, § 4.4).
TEST_F(MeshPortTest, ARecordFoundBesideAnOpenTowardAPeerBookedAloneCutsTheBookedDialAndReaches) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.b.LoopbackMultiaddr()}));
  const std::string booked_at = "/ip4/203.0.113.16/udp/9/adp/2/p2p/" + net.peer; // answers nothing
  auto booked = net.a.connectivity.Dial()->BookBehind(net.peer, booked_at, 60s);
  ASSERT_TRUE(booked) << booked.error().message;
  ASSERT_TRUE(net.RegisteredAt(booked_at));
  auto lookups = std::make_shared<std::atomic<int>>(0);
  net.a.connectivity.HoldLookUpsAfterMissForTest([lookups](const std::function<void()>& go) {
    ++*lookups;
    go();
  });
  const auto started = std::chrono::steady_clock::now();
  const auto opened = OpenAndWait(*net.port, net.peer, 30s);
  const auto took = std::chrono::steady_clock::now() - started;
  net.a.connectivity.HoldLookUpsAfterMissForTest({});
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_LT(took, 4s) << "the booked dial was cut";
  EXPECT_EQ(lookups->load(), 1) << "the lookup beside the reach";
  EXPECT_EQ(net.port->ReachesStartedForTest(), 1U) << "one reach";
  EXPECT_EQ(net.a.connectivity.Dial()->HeldMultiaddr(net.peer), net.b.LoopbackMultiaddr());
  auto session = opened->value().channel.session;
  net.a.host.RunOnLane([&session]() { session.reset(); });
  booked->End();
}

// The lookup beside the reach to a peer booked alone finds nothing (B published no record): the dial at the booked
// address is left to run, and the reach's end looks no more (docs/PEER_REACH.md § 4.2c). The booked address answers
// nothing, so the dial ends at its budget (2 s here), long after the lookup answered, and the open fails with the
// reach's own failure.
TEST_F(MeshPortTest, ALookupBesideAnOpenTowardAPeerBookedAloneThatFindsNothingLeavesTheBookedDial) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  net.port->SetReachDialBudgetMsForTest(2000);
  const std::string booked_at = "/ip4/203.0.113.17/udp/9/adp/2/p2p/" + net.peer; // answers nothing
  auto booked = net.a.connectivity.Dial()->BookBehind(net.peer, booked_at, 60s);
  ASSERT_TRUE(booked) << booked.error().message;
  ASSERT_TRUE(net.RegisteredAt(booked_at));
  auto lookups = std::make_shared<std::atomic<int>>(0);
  net.a.connectivity.HoldLookUpsAfterMissForTest([lookups](const std::function<void()>& go) {
    ++*lookups;
    go();
  });
  const auto started = std::chrono::steady_clock::now();
  auto dial_ended = std::make_shared<std::atomic<int64_t>>(-1); // ms after the open, at the dial's first end
  // The listener outlives this row's test body (one per stack): it writes through shared state only.
  (void)MeshHostInternal::Amp(net.a.host)
      ->Runtime()
      .AddLinkEventListener([dial_ended, started, peer = net.peer](const pp::amp::LinkEvent& e) {
        if ((e.peer_id == peer || e.dial_key == peer) && e.kind != pp::amp::LinkEvent::Kind::Connected) {
          int64_t unset = -1;
          (void)dial_ended->compare_exchange_strong(
              unset, std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started)
                         .count());
        }
      });
  const DhtOpsStats before = MeshHostInternal::AmpDht(net.a.host)->Stats();
  const auto opened = OpenAndWait(*net.port, net.peer, 60s);
  net.a.connectivity.HoldLookUpsAfterMissForTest({});
  ASSERT_TRUE(opened.has_value());
  ASSERT_FALSE(*opened);
  EXPECT_EQ(lookups->load(), 1) << "the lookup beside the reach, and none at its end";
  EXPECT_EQ(MeshHostInternal::AmpDht(net.a.host)->Stats().find_peer_issued, before.find_peer_issued + 1) << "one walk";
  EXPECT_EQ(net.port->ReachesStartedForTest(), 1U) << "one reach";
  EXPECT_GE(dial_ended->load(), 1500) << "the booked dial ran to its budget";
  EXPECT_EQ(net.a.connectivity.Dial()->PreferredMultiaddr(net.peer), booked_at) << "the booking stands";
  booked->End();
}

/**
 * A's own addresses for `peer` forgotten, with its links, as the undo of a lookup's registration or a relay's end. An
 * inbound link of B's that A has not yet seen close can register B's address again: both are done until neither
 * comes back.
 */
bool ForgetPeersOwn(BesideTheReach& net) {
  const auto until = std::chrono::steady_clock::now() + 10s;
  while ((net.a.connectivity.Dial()->IsConnected(net.peer) ||
          net.a.connectivity.Dial()->IsDialableByOwnAddress(net.peer)) &&
         std::chrono::steady_clock::now() < until) {
    net.a.connectivity.Dial()->DropLink(net.peer);
    MeshHostInternal::Amp(net.a.host)->Runtime().UnregisterEndpoint(net.peer);
    std::this_thread::sleep_for(100ms);
  }
  return !net.a.connectivity.Dial()->IsConnected(net.peer) &&
         !net.a.connectivity.Dial()->IsDialableByOwnAddress(net.peer);
}

// The record a lookup registered last, dialled by the reach at its one address and failed there (C answers as itself),
// then the peer's own addresses gone from the dial book before the lookup after the miss runs: the book holding none
// of them does not make that record a way again. Every way it names was tried since the reach began, so the lookup
// looks past it and walks (docs/DHT.md § 4.4): the failed address is not registered, nor dialled, again.
TEST_F(MeshPortTest, AfterAMissTheRecordALookupRegisteredAndTheReachTriedIsLookedPastOnceTheBookHoldsNoneOfThePeers) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  AmpDhtProtocol* dht = MeshHostInternal::AmpDht(net.a.host);
  ASSERT_NE(dht, nullptr);
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.answered_by_c}));
  auto found = std::make_shared<std::promise<bool>>();
  net.a.connectivity.LookUpPeer(net.peer, [found](bool known) { found->set_value(known); });
  auto known = found->get_future();
  ASSERT_EQ(known.wait_for(10s), std::future_status::ready);
  ASSERT_TRUE(known.get());
  ASSERT_TRUE(net.RegisteredAt(net.answered_by_c)) << "the lookup registered the record";

  // The reach dials it there and fails.
  auto failed = std::make_shared<std::promise<pp::amp::LinkRoe>>();
  auto dial = failed->get_future();
  pp::mesh::test::EnsureAssociation(net.a.host, net.peer,
                                    [failed](pp::amp::LinkRoe r) { failed->set_value(std::move(r)); });
  ASSERT_EQ(dial.wait_for(12s), std::future_status::ready);
  ASSERT_FALSE(dial.get());
  const auto tried_there = [&net]() {
    std::vector<int64_t> at;
    for (const PeerReachFacts::Tried& t : net.a.connectivity.ReachFacts(net.peer).dial_tried) {
      if (t.address == net.answered_by_c) {
        at.push_back(t.at_ms);
      }
    }
    return at;
  };
  std::vector<int64_t> tried;
  for (int i = 0; i < 100 && (tried = tried_there()).empty(); ++i) {
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_EQ(tried.size(), 1U) << "tried at the record's address, and failed";
  const int64_t reach_started = tried.front(); // the reach began at that dial at the latest

  // B's own addresses leave the dial book before the lookup after the miss runs.
  ASSERT_TRUE(ForgetPeersOwn(net));
  ASSERT_EQ(dht->LocalRecord(net.peer).value_or(PeerRoutingRecord{}).seq, 1000);

  const DhtOpsStats before = dht->Stats();
  auto answers = std::make_shared<FoundAnswers>();
  net.a.connectivity.LookUpPeerAfterMiss(
      net.peer, MeshConnectivity::ReachTried{reach_started, {}},
      [answers](MeshConnectivity::PeerLookUp found) { answers->Fn()(std::move(found)); });
  const auto looked = answers->Wait(10s);
  ASSERT_TRUE(looked.has_value());
  EXPECT_FALSE(looked->known) << "looked past: its one way was tried";
  EXPECT_TRUE(looked->nothing_newer);
  EXPECT_EQ(dht->Stats().after_miss_lookups, before.after_miss_lookups + 1) << "it walked";
  EXPECT_FALSE(net.a.connectivity.Dial()->IsDialableByOwnAddress(net.peer)) << "not registered again";
  std::this_thread::sleep_for(500ms);
  EXPECT_EQ(tried_there(), tried) << "nor dialled again";
}

// A record a lookup registered, the peer's own addresses forgotten since, then the peer booked alone at an address
// where nothing answers: an open's lookup beside the reach takes that record as a way again (none of it is in the dial
// book) and reaches B where it says, in one reach, well before the booked dial's silence (8 s) ends.
TEST_F(MeshPortTest, AnOpenTowardAPeerBookedAloneReachesTheRecordALookupRegisteredBefore) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.b.LoopbackMultiaddr()}));
  auto found = std::make_shared<std::promise<bool>>();
  net.a.connectivity.LookUpPeer(net.peer, [found](bool known) { found->set_value(known); });
  auto known = found->get_future();
  ASSERT_EQ(known.wait_for(10s), std::future_status::ready);
  ASSERT_TRUE(known.get());
  ASSERT_TRUE(ForgetPeersOwn(net));
  const std::string booked_at = "/ip4/203.0.113.20/udp/9/adp/2/p2p/" + net.peer; // answers nothing
  auto booked = net.a.connectivity.Dial()->BookBehind(net.peer, booked_at, 60s);
  ASSERT_TRUE(booked) << booked.error().message;
  ASSERT_TRUE(net.RegisteredAt(booked_at));
  // The lookup beside the reach waits until the dial at the booked address is under way.
  auto held = std::make_shared<std::promise<std::function<void()>>>();
  net.a.connectivity.HoldLookUpsAfterMissForTest(
      [held](const std::function<void()>& go) { held->set_value(go); }); // once: a second would throw
  const uint64_t reaches = net.port->ReachesStartedForTest();
  const auto started = std::chrono::steady_clock::now();
  auto opening = std::async(std::launch::async, [&net]() { return OpenAndWait(*net.port, net.peer, 30s); });
  auto go = held->get_future();
  ASSERT_EQ(go.wait_for(10s), std::future_status::ready) << "a lookup beside the reach";
  std::this_thread::sleep_for(500ms); // the booked dial is out (its silence is 8 s)
  go.get()();
  const auto opened = opening.get();
  const auto took = std::chrono::steady_clock::now() - started;
  net.a.connectivity.HoldLookUpsAfterMissForTest({});
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_LT(took, 4s) << "reached at the record's address, well before the booked dial's silence ends";
  EXPECT_EQ(net.port->ReachesStartedForTest(), reaches + 1) << "one reach";
  EXPECT_EQ(net.a.connectivity.Dial()->HeldMultiaddr(net.peer), net.b.LoopbackMultiaddr());
  auto session = opened->value().channel.session;
  net.a.host.RunOnLane([&session]() { session.reset(); });
  booked->End();
}

// Under MeshDhtLookup::AfterMiss, a record a lookup registered, the peer's own addresses forgotten since, then the
// peer booked alone at an address where nothing answers: the open dials the booked address only, and the lookup at
// its reach's end takes that record as a way again (none of it is in the dial book) with no walk, and reaches B where
// it says. The reach's dials found the booked key in the dial book, so it is the book, read when the lookup runs, that
// says the record was not dialled.
TEST_F(MeshPortTest, AReachToAPeerBookedAloneLooksItUpAtItsEndAndReachesTheRecordALookupRegisteredBefore) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  net.port->SetReachDialBudgetMsForTest(2000);
  MeshHopPolicy after_miss;
  after_miss.dht_lookup = MeshDhtLookup::AfterMiss;
  net.a.connectivity.SetHopPolicy(after_miss);
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.b.LoopbackMultiaddr()}));
  auto found = std::make_shared<std::promise<bool>>();
  net.a.connectivity.LookUpPeer(net.peer, [found](bool known) { found->set_value(known); });
  auto known = found->get_future();
  ASSERT_EQ(known.wait_for(10s), std::future_status::ready);
  ASSERT_TRUE(known.get());
  ASSERT_TRUE(ForgetPeersOwn(net));
  const std::string booked_at = "/ip4/203.0.113.22/udp/9/adp/2/p2p/" + net.peer; // answers nothing
  auto booked = net.a.connectivity.Dial()->BookBehind(net.peer, booked_at, 60s);
  ASSERT_TRUE(booked) << booked.error().message;
  ASSERT_TRUE(net.RegisteredAt(booked_at));
  auto lookups = std::make_shared<std::atomic<int>>(0);
  net.a.connectivity.HoldLookUpsAfterMissForTest([lookups](const std::function<void()>& go) {
    ++*lookups;
    go();
  });
  const DhtOpsStats before = MeshHostInternal::AmpDht(net.a.host)->Stats();
  const auto opened = OpenAndWait(*net.port, net.peer, 30s);
  net.a.connectivity.HoldLookUpsAfterMissForTest({});
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(*opened) << opened->error().message;
  EXPECT_EQ(lookups->load(), 1) << "one lookup, at the reach's end";
  EXPECT_EQ(MeshHostInternal::AmpDht(net.a.host)->Stats().find_peer_issued, before.find_peer_issued) << "no walk";
  EXPECT_EQ(net.a.connectivity.Dial()->HeldMultiaddr(net.peer), net.b.LoopbackMultiaddr());
  auto session = opened->value().channel.session;
  net.a.host.RunOnLane([&session]() { session.reset(); });
  booked->End();
}

// Two opens toward a peer booked alone, one after the other within a minute, the peer's own addresses and link
// forgotten between them: each reaches B at its record's address, the second as the first, though a lookup after a
// miss of the same peer within the minute may not walk again. Each makes its one lookup beside the reach: an open
// that found B's own address registered again would make none. Each lookup runs while the dial to the booked address
// is out (none of that open's attempts there has ended), so the record is reached beside the reach. In the second open
// the record is not newer, so nothing is cut: registering it puts its address first, and the booked attempt ends on
// Amp's short per-candidate budget. The row reads the lookup's order and where each open's link stands, not how long
// the open took: that rests on Amp's dial budgets and on how soon B's lane answers.
TEST_F(MeshPortTest, TwoOpensTowardAPeerBookedAloneEachReachTheRecord) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.b.LoopbackMultiaddr()}));
  const std::string booked_at = "/ip4/203.0.113.21/udp/9/adp/2/p2p/" + net.peer; // answers nothing
  auto booked = net.a.connectivity.Dial()->BookBehind(net.peer, booked_at, 60s);
  ASSERT_TRUE(booked) << booked.error().message;
  ASSERT_TRUE(net.RegisteredAt(booked_at));
  struct Seen {
    std::mutex mu;
    size_t booked_ended = 0;                // attempts at the booked address that ended
    std::vector<size_t> ended_at_each_look; // booked_ended as each lookup ran
  };
  auto seen = std::make_shared<Seen>();
  // The listener outlives this row's test body (one per stack): it writes through shared state only.
  (void)MeshHostInternal::Amp(net.a.host)
      ->Runtime()
      .AddLinkEventListener(
          [seen, at = pp::adp::IpEndpoint::V4(203, 0, 113, 21, 9), peer = net.peer](const pp::amp::LinkEvent& e) {
            if ((e.peer_id == peer || e.dial_key == peer) && e.kind == pp::amp::LinkEvent::Kind::Dropped && e.remote &&
                *e.remote == at) {
              std::lock_guard lock(seen->mu);
              ++seen->booked_ended;
            }
          });
  net.a.connectivity.HoldLookUpsAfterMissForTest([seen](const std::function<void()>& go) {
    {
      std::lock_guard lock(seen->mu);
      seen->ended_at_each_look.push_back(seen->booked_ended);
    }
    go();
  });
  for (int open = 0; open < 2; ++open) {
    const uint64_t reaches = net.port->ReachesStartedForTest();
    size_t looked = 0;
    size_t ended_before = 0;
    {
      std::lock_guard lock(seen->mu);
      looked = seen->ended_at_each_look.size();
      ended_before = seen->booked_ended;
    }
    const auto opened = OpenAndWait(*net.port, net.peer, 30s);
    ASSERT_TRUE(opened.has_value()) << open;
    ASSERT_TRUE(*opened) << open << ": " << opened->error().message;
    EXPECT_EQ(net.a.connectivity.Dial()->HeldMultiaddr(net.peer), net.b.LoopbackMultiaddr())
        << open << ": reached at the record's address";
    EXPECT_EQ(net.port->ReachesStartedForTest(), reaches + 1) << open << ": one reach";
    {
      std::lock_guard lock(seen->mu);
      ASSERT_EQ(seen->ended_at_each_look.size(), looked + 1) << open << ": one lookup";
      EXPECT_EQ(seen->ended_at_each_look.back(), ended_before)
          << open << ": the lookup ran while the dial to the booked address was out";
      EXPECT_GT(seen->booked_ended, ended_before) << open << ": the booked address was dialled";
    }
    auto session = opened->value().channel.session;
    net.a.host.RunOnLane([&session]() { session.reset(); });
    ASSERT_TRUE(ForgetPeersOwn(net)) << open;
    EXPECT_EQ(net.a.connectivity.Dial()->PreferredMultiaddr(net.peer), booked_at) << open << ": booked alone again";
  }
  net.a.connectivity.HoldLookUpsAfterMissForTest({});
  booked->End();
}

// With the DHT's lookups off (MeshDhtLookup::Off, or the older dht_peer_lookup of false), an open toward a peer booked
// alone dials the booked address and looks nothing up, before, beside or after its reach (docs/PEER_REACH.md § 4.2c):
// B's record is in the DHT, so a lookup would have reached B.
TEST_F(MeshPortTest, AnOpenTowardAPeerBookedAloneWithTheDhtOffLooksNothingUp) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  net.port->SetReachDialBudgetMsForTest(2000);
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.b.LoopbackMultiaddr()}));
  const std::string booked_at = "/ip4/203.0.113.19/udp/9/adp/2/p2p/" + net.peer; // answers nothing
  auto booked = net.a.connectivity.Dial()->BookBehind(net.peer, booked_at, 60s);
  ASSERT_TRUE(booked) << booked.error().message;
  ASSERT_TRUE(net.RegisteredAt(booked_at));
  auto lookups = std::make_shared<std::atomic<int>>(0);
  net.a.connectivity.HoldLookUpsAfterMissForTest([lookups](const std::function<void()>& go) {
    ++*lookups;
    go();
  });
  auto dials_ended = std::make_shared<std::atomic<int>>(0);
  // The listener outlives this row's test body (one per stack): it writes through shared state only.
  (void)MeshHostInternal::Amp(net.a.host)
      ->Runtime()
      .AddLinkEventListener([dials_ended, peer = net.peer](const pp::amp::LinkEvent& e) {
        if ((e.peer_id == peer || e.dial_key == peer) && e.kind == pp::amp::LinkEvent::Kind::DialFailed) {
          ++*dials_ended;
        }
      });
  MeshHopPolicy off;
  off.dht_lookup = MeshDhtLookup::Off;
  MeshHopPolicy switched_off; // the older switch: false is Off whatever dht_lookup says
  switched_off.dht_peer_lookup = false;
  for (const MeshHopPolicy& never : {off, switched_off}) {
    net.a.connectivity.SetHopPolicy(never);
    const DhtOpsStats before = MeshHostInternal::AmpDht(net.a.host)->Stats();
    const uint64_t reaches = net.port->ReachesStartedForTest();
    const int dialled = dials_ended->load();
    const auto opened = OpenAndWait(*net.port, net.peer, 20s);
    ASSERT_TRUE(opened.has_value());
    EXPECT_FALSE(*opened) << "the booked address answers nothing, and nothing was looked up";
    EXPECT_EQ(net.port->ReachesStartedForTest(), reaches + 1) << "one reach";
    EXPECT_GT(dials_ended->load(), dialled) << "the booked address was dialled";
    std::this_thread::sleep_for(500ms); // a lookup of B at S answers within a few ms here
    EXPECT_EQ(lookups->load(), 0) << "no lookup beside or after the reach";
    EXPECT_EQ(MeshHostInternal::AmpDht(net.a.host)->Stats().find_peer_issued, before.find_peer_issued) << "no walk";
    EXPECT_EQ(net.a.connectivity.Dial()->PreferredMultiaddr(net.peer), booked_at) << "nothing found";
  }
  net.a.connectivity.HoldLookUpsAfterMissForTest({});
  booked->End();
}

// An open toward a peer booked alone that the direct-connections audience holds makes no lookup, before, beside or
// after its reach (docs/PEER_REACH.md § 4.2c): B is a peer the policy does not know.
TEST_F(MeshPortTest, AnOpenTowardAPeerBookedAloneTheAudienceHoldsLooksNothingUp) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  net.port->SetReachDialBudgetMsForTest(2000);
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.b.LoopbackMultiaddr()}));
  const std::string booked_at = "/ip4/203.0.113.18/udp/9/adp/2/p2p/" + net.peer; // answers nothing
  auto booked = net.a.connectivity.Dial()->BookBehind(net.peer, booked_at, 60s);
  ASSERT_TRUE(booked) << booked.error().message;
  ASSERT_TRUE(net.RegisteredAt(booked_at));
  AddressDisclosureGate gate;
  gate.Publish(AddressDisclosurePolicy{}); // contacts only, and B is none
  net.a.host.SetAddressDisclosure(&gate);
  auto lookups = std::make_shared<std::atomic<int>>(0);
  net.a.connectivity.HoldLookUpsAfterMissForTest([lookups](const std::function<void()>& go) {
    ++*lookups;
    go();
  });
  const DhtOpsStats before = MeshHostInternal::AmpDht(net.a.host)->Stats();
  const auto opened = OpenAndWait(*net.port, net.peer, 20s);
  net.a.connectivity.HoldLookUpsAfterMissForTest({});
  ASSERT_TRUE(opened.has_value());
  EXPECT_FALSE(*opened) << "no relay here, so the circuit is the only way";
  std::this_thread::sleep_for(1500ms); // a lookup of B at S answers within a few ms here
  EXPECT_EQ(lookups->load(), 0) << "no lookup beside or after the reach";
  EXPECT_EQ(MeshHostInternal::AmpDht(net.a.host)->Stats().find_peer_issued, before.find_peer_issued) << "no walk";
  EXPECT_NE(net.a.connectivity.Dial()->PreferredMultiaddr(net.peer), net.b.LoopbackMultiaddr()) << "nothing found";
  net.a.host.SetAddressDisclosure(nullptr);
  booked->End();
}

// A record naming no LAN address keeps the LAN address the peer is dialled at as its own (docs/PEER_REACH.md § 4.4),
// and never one booked behind there: B booked alone at an address on this host's LAN (10.255.254.0/24, named as this
// host's LAN for the test, so the row runs on every host), its record's address is what the key holds as its own after
// the lookup.
TEST_F(MeshPortTest, ARecordNamingNoLanAddressKeepsNoLanAddressBookedBehind) {
  BesideTheReach net;
  ASSERT_TRUE(net.Start());
  net.a.connectivity.SetLanIpv4HostsForTest(std::vector<std::string>{"10.255.254.1"});
  const std::string on_lan = AtHost("10.255.254.2", net.b.LoopbackMultiaddr()); // nobody there
  auto booked = net.a.connectivity.Dial()->BookBehind(net.peer, on_lan, 30s);
  ASSERT_TRUE(booked) << booked.error().message;
  ASSERT_TRUE(net.RegisteredAt(on_lan));
  ASSERT_TRUE(StoreOwnRecord(net.b, net.s, 1000, 60, {net.b.LoopbackMultiaddr()}));
  auto answers = std::make_shared<FoundAnswers>();
  net.a.connectivity.LookUpPeerAfterMiss(
      net.peer, [answers](MeshConnectivity::PeerLookUp found) { answers->Fn()(std::move(found)); });
  const auto found = answers->Wait(10s);
  ASSERT_TRUE(found.has_value());
  ASSERT_TRUE(found->known) << "registered";
  EXPECT_EQ(net.a.connectivity.Dial()->HeldMultiaddr(net.peer), net.b.LoopbackMultiaddr()) << "the record's, not kept";
  booked->End();
}

} // namespace
} // namespace pp::mesh
