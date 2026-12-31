#include "amp/L1/Clock.h"
#include "mesh/host/MeshHostInternal.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L1/OsUdpDatagramIo.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "crypto/MlDsa.h"
#include "crypto/PeerId.h"
#include "mesh/host/MeshHost.h"
#include "mesh/host/UdpSocketProbe.h"
#include "mesh/reachability/punch/AmpPunchCoordinator.h"
#include "mesh/testing/mesh_harness_support.h"

#include <gtest/gtest.h>
#include <optional>
#include <sodium.h>
#include <string>
#include <thread>
#include <vector>

namespace pp::mesh {
namespace {

// iOS's dead socket after a suspend: sends leave, nothing is ever received. A reopen heals it
// when `heals`; otherwise it is refused as by in-memory IO.
class DeafDatagramIo final : public pp::adp::DatagramIo {
public:
  DeafDatagramIo(std::shared_ptr<pp::adp::DatagramIo> inner, bool heals) : inner_(std::move(inner)), heals_(heals) {}
  Roe<void> SendTo(const pp::adp::IpEndpoint& peer, std::span<const uint8_t> datagram) override {
    return inner_->SendTo(peer, datagram);
  }
  Roe<std::optional<std::pair<pp::adp::IpEndpoint, std::vector<uint8_t>>>> RecvFrom() override {
    if (deaf_) {
      return Error("recvfrom errno=57");
    }
    return inner_->RecvFrom();
  }
  pp::adp::IpEndpoint LocalEndpoint() const override { return inner_->LocalEndpoint(); }
  Roe<void> Reopen() override {
    if (!heals_) {
      return inner_->Reopen();
    }
    deaf_ = false;
    ++reopens_;
    if (reopen_to_) {
      inner_ = std::move(reopen_to_); // a port the system picked, in use now: bound on another
    }
    return {};
  }
  int reopens_ = 0;
  /** Where a reopen binds instead (another port); none: its own. */
  std::shared_ptr<pp::adp::DatagramIo> reopen_to_;

private:
  std::shared_ptr<pp::adp::DatagramIo> inner_;
  bool heals_ = false;
  bool deaf_ = true;
};

class UdpSocketProbeTest : public ::testing::Test {
protected:
  void SetUp() override { ASSERT_GE(sodium_init(), 0); }

  void Attach(const std::shared_ptr<pp::adp::DatagramIo>& io) { Attach(io, clock_); }

  void Attach(const std::shared_ptr<pp::adp::DatagramIo>& io, const std::shared_ptr<pp::adp::Clock>& clock) {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    ASSERT_TRUE(static_cast<bool>(keys));
    pp::amp::MshIdentity identity;
    identity.ml_dsa_secret_key = std::move(keys->secret_key);
    identity.ml_dsa_public_key = std::move(keys->public_key);
    auto peer_id = crypto::PeerIdFromMlDsaPublicKey(identity.ml_dsa_public_key);
    ASSERT_TRUE(static_cast<bool>(peer_id));
    pp::amp::AmpStack::Config cfg;
    cfg.identity = std::move(identity);
    cfg.local_peer_id = *peer_id;
    cfg.link_config = pp::mesh::test::AmpMeshTestLinkConfig();
    auto stack = pp::amp::AmpStack::Create(io, clock, cfg);
    ASSERT_TRUE(static_cast<bool>(stack));
    auto ma = pp::amp::FormatAdpMultiaddr(io->LocalEndpoint(), *peer_id);
    ASSERT_TRUE(static_cast<bool>(ma));
    ASSERT_TRUE(static_cast<bool>(MeshHostInternal::AttachAmpStack(host_, std::move(*stack), *ma)));
  }

  /** Drives the host (manual drive) for `ms` of Amp time, or until the probe answered. */
  void DriveFor(int64_t ms) {
    for (int64_t t = 0; t <= ms && !result_; t += 50) {
      host_.Tick();
      clock_->Advance(50);
    }
    host_.Tick();
  }

  /** EnsureUdpSocketAlive, driven until it answered. */
  std::optional<UdpSocketCheck> Ensure() {
    std::optional<UdpSocketCheck> check;
    host_.SetOnUdpSocketCheck([&check](const UdpSocketCheck& c) { check = c; });
    host_.EnsureUdpSocketAlive(UdpSocketCheckReason::Requested);
    for (int i = 0; i < 100 && !check; ++i) {
      host_.Tick();
      clock_->Advance(50);
    }
    host_.SetOnUdpSocketCheck({});
    return check;
  }

  void TearDown() override { host_.Stop(); }

  std::shared_ptr<pp::adp::VirtualClock> clock_ = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub_ = pp::adp::MemoryDatagramIo::MakeHub();
  const pp::adp::IpEndpoint addr_ = pp::adp::IpEndpoint::V4(10, 0, 0, 9, 1000);
  MeshHost host_{MeshExecutors{}, MetricsRegistry::Global()};
  std::optional<UdpSocketProbeResult> result_;
};

TEST_F(UdpSocketProbeTest, ALiveSocketIsLeftAlone) {
  auto io = std::make_shared<DeafDatagramIo>(std::make_shared<pp::adp::MemoryDatagramIo>(hub_, addr_), true);
  ASSERT_TRUE(static_cast<bool>(io->Reopen())); // hears from the start
  Attach(io);
  const auto check = Ensure();
  ASSERT_TRUE(check.has_value());
  EXPECT_TRUE(check->was_alive);
  EXPECT_TRUE(check->alive);
  EXPECT_FALSE(check->reopened);
  EXPECT_EQ(io->reopens_, 1) << "no reopen beyond the test's own";
}

TEST_F(UdpSocketProbeTest, ADeadSocketIsReopenedAndHearsAgain) {
  auto io = std::make_shared<DeafDatagramIo>(std::make_shared<pp::adp::MemoryDatagramIo>(hub_, addr_), true);
  Attach(io);
  const auto check = Ensure();
  ASSERT_TRUE(check.has_value());
  EXPECT_FALSE(check->was_alive);
  EXPECT_TRUE(check->reopened);
  EXPECT_TRUE(check->alive) << check->error;
  EXPECT_NE(check->error.find("nothing received"), std::string::npos) << check->error; // Amp adds how long
  EXPECT_FALSE(check->port_changed);
  EXPECT_EQ(io->reopens_, 1);
}

// A reopen that came back on another port: the host's listen address, the addresses it advertises and its punch
// candidates name the new port before the check's observer is told.
TEST_F(UdpSocketProbeTest, AReopenOnAnotherPortMovesTheHostsAddressesBeforeTheCheckIsTold) {
  auto io = std::make_shared<DeafDatagramIo>(std::make_shared<pp::adp::MemoryDatagramIo>(hub_, addr_), true);
  const pp::adp::IpEndpoint moved_to = pp::adp::IpEndpoint::V4(10, 0, 0, 9, 1001);
  io->reopen_to_ = std::make_shared<pp::adp::MemoryDatagramIo>(hub_, moved_to);
  Attach(io);
  const std::string listen_before = host_.AmpListenMultiaddr();
  ASSERT_NE(listen_before.find("/udp/1000/"), std::string::npos) << listen_before;
  auto parsed = pp::amp::ParseAdpMultiaddr(listen_before);
  ASSERT_TRUE(static_cast<bool>(parsed));
  const auto expected = pp::amp::FormatAdpMultiaddr(moved_to, parsed->peer_id);
  ASSERT_TRUE(static_cast<bool>(expected));

  std::optional<UdpSocketCheck> check;
  std::string listen_when_told;
  std::vector<std::string> advertised_when_told;
  std::vector<std::string> candidates_when_told;
  host_.SetOnUdpSocketCheck([&](const UdpSocketCheck& c) {
    check = c;
    listen_when_told = host_.AmpListenMultiaddr();
    advertised_when_told = host_.AdvertisedListenMultiaddrs();
    if (const AmpPunchCoordinator* punch = MeshHostInternal::AmpPunch(host_)) {
      candidates_when_told = punch->LocalCandidateAddrs();
    }
  });
  host_.EnsureUdpSocketAlive(UdpSocketCheckReason::Requested);
  for (int i = 0; i < 100 && !check; ++i) {
    host_.Tick();
    clock_->Advance(50);
  }
  host_.SetOnUdpSocketCheck({});
  ASSERT_TRUE(check.has_value());
  EXPECT_TRUE(check->reopened);
  EXPECT_TRUE(check->port_changed);
  EXPECT_TRUE(check->alive) << check->error;
  EXPECT_EQ(listen_when_told, *expected);
  ASSERT_FALSE(advertised_when_told.empty());
  for (const std::string& ma : advertised_when_told) {
    EXPECT_NE(ma.find("/udp/1001/"), std::string::npos) << ma;
  }
  ASSERT_NE(MeshHostInternal::AmpPunch(host_), nullptr);
  ASSERT_FALSE(candidates_when_told.empty());
  for (const std::string& ma : candidates_when_told) {
    EXPECT_EQ(ma.find("/udp/1000/"), std::string::npos) << ma;
  }
}

TEST_F(UdpSocketProbeTest, ASocketThatCannotBeReopenedStaysDeadAndSaysWhy) {
  Attach(std::make_shared<DeafDatagramIo>(std::make_shared<pp::adp::MemoryDatagramIo>(hub_, addr_), false));
  const auto check = Ensure();
  ASSERT_TRUE(check.has_value());
  EXPECT_FALSE(check->reopened);
  EXPECT_FALSE(check->alive);
  EXPECT_NE(check->error.find("reopen failed"), std::string::npos) << check->error;
}

// iOS resume: the foreground and a path update arrive together — one check, one reopen.
TEST_F(UdpSocketProbeTest, ChecksAskedTogetherReopenOnce) {
  auto io = std::make_shared<DeafDatagramIo>(std::make_shared<pp::adp::MemoryDatagramIo>(hub_, addr_), true);
  Attach(io);
  std::vector<UdpSocketCheck> checks;
  host_.SetOnUdpSocketCheck([&checks](const UdpSocketCheck& c) { checks.push_back(c); });
  host_.EnsureUdpSocketAlive(UdpSocketCheckReason::Requested);
  host_.EnsureUdpSocketAlive(UdpSocketCheckReason::NetworkChange);
  for (int i = 0; i < 100; ++i) {
    host_.Tick();
    clock_->Advance(50);
  }
  ASSERT_EQ(checks.size(), 1u);
  EXPECT_EQ(checks[0].reason, UdpSocketCheckReason::Requested);
  EXPECT_TRUE(checks[0].alive) << checks[0].error;
  EXPECT_EQ(io->reopens_, 1);

  host_.EnsureUdpSocketAlive(UdpSocketCheckReason::Requested); // done: the next one runs
  for (int i = 0; i < 100 && checks.size() < 2; ++i) {
    host_.Tick();
    clock_->Advance(50);
  }
  ASSERT_EQ(checks.size(), 2u);
  EXPECT_TRUE(checks[1].was_alive);
  host_.SetOnUdpSocketCheck({});
}

TEST_F(UdpSocketProbeTest, ANetworkChangeChecksTheSocketAndReopensADeadOne) {
  auto io = std::make_shared<DeafDatagramIo>(std::make_shared<pp::adp::MemoryDatagramIo>(hub_, addr_), true);
  Attach(io);
  std::optional<UdpSocketCheck> check;
  host_.SetOnUdpSocketCheck([&check](const UdpSocketCheck& c) { check = c; });
  host_.OnLocalNetworkChanged(LocalNetworkChange{.was_online = true, .online = true, .attachment_changed = true});
  for (int i = 0; i < 100 && !check; ++i) {
    host_.Tick();
    clock_->Advance(50);
  }
  ASSERT_TRUE(check.has_value());
  EXPECT_EQ(check->reason, UdpSocketCheckReason::NetworkChange);
  EXPECT_TRUE(check->reopened);
  EXPECT_TRUE(check->alive) << check->error;
  host_.SetOnUdpSocketCheck({});
}

// A receive that fails (iOS's defunct socket says ENOTCONN on every read) checks the socket and reopens a dead one:
// before, Endpoint::Pump dropped the error and the socket stayed dead until the next network change or foreground.
TEST_F(UdpSocketProbeTest, AReceiveErrorChecksTheSocketAndReopensADeadOne) {
  auto io = std::make_shared<DeafDatagramIo>(std::make_shared<pp::adp::MemoryDatagramIo>(hub_, addr_), true);
  Attach(io);
  std::optional<UdpSocketCheck> check;
  host_.SetOnUdpSocketCheck([&check](const UdpSocketCheck& c) { check = c; });
  for (int i = 0; i < 100 && !check; ++i) {
    host_.Tick();
    clock_->Advance(50);
  }
  ASSERT_TRUE(check.has_value()) << "the failing receive was told";
  EXPECT_EQ(check->reason, UdpSocketCheckReason::ReceiveError);
  EXPECT_TRUE(check->reopened);
  EXPECT_TRUE(check->alive) << check->error;
  EXPECT_EQ(io->reopens_, 1);
  host_.SetOnUdpSocketCheck({});
}

// A socket that stays dead fails every round: it is checked now and then, not every round.
TEST_F(UdpSocketProbeTest, ASocketThatKeepsFailingIsCheckedNowAndThen) {
  Attach(std::make_shared<DeafDatagramIo>(std::make_shared<pp::adp::MemoryDatagramIo>(hub_, addr_), false));
  std::vector<UdpSocketCheck> checks;
  host_.SetOnUdpSocketCheck([&checks](const UdpSocketCheck& c) { checks.push_back(c); });
  const int64_t span = 3 * kReceiveErrorCheckGap.count();
  for (int64_t t = 0; t < span; t += 50) {
    host_.Tick();
    clock_->Advance(50);
  }
  host_.SetOnUdpSocketCheck({});
  EXPECT_GE(checks.size(), 2u);
  EXPECT_LE(checks.size(), 4u);
  for (const auto& c : checks) {
    EXPECT_EQ(c.reason, UdpSocketCheckReason::ReceiveError);
    EXPECT_FALSE(c.alive);
  }
}

// The product's socket: dual-stack, bound to any — the probe goes to [::1] on its own port.
TEST_F(UdpSocketProbeTest, AnOsSocketBoundToAnyHearsItselfOverLoopback) {
  auto bound = pp::adp::OsUdpDatagramIo::Bind(pp::adp::IpEndpoint::V6({}, 0));
  if (!bound) {
    bound = pp::adp::OsUdpDatagramIo::Bind(pp::adp::IpEndpoint::V4(0, 0, 0, 0, 0));
  }
  ASSERT_TRUE(static_cast<bool>(bound)) << bound.error().message;
  Attach(std::shared_ptr<pp::adp::DatagramIo>(std::move(*bound)), std::make_shared<pp::adp::WallClock>());
  std::optional<UdpSocketCheck> check;
  host_.SetOnUdpSocketCheck([&check](const UdpSocketCheck& c) { check = c; });
  host_.EnsureUdpSocketAlive(UdpSocketCheckReason::Requested);
  for (int i = 0; i < 300 && !check; ++i) {
    host_.Tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  host_.SetOnUdpSocketCheck({});
  ASSERT_TRUE(check.has_value());
  EXPECT_TRUE(check->was_alive) << check->error;
}

TEST(UdpSocketProbeTargetTest, AnUnboundAddressProbesLoopbackOfItsFamily) {
  EXPECT_EQ(UdpSocketProbeTarget(pp::adp::IpEndpoint::V4(0, 0, 0, 0, 4001)),
            pp::adp::IpEndpoint::V4(127, 0, 0, 1, 4001));
  std::array<uint8_t, 16> loopback{};
  loopback[15] = 1;
  EXPECT_EQ(UdpSocketProbeTarget(pp::adp::IpEndpoint::V6({}, 4001)), pp::adp::IpEndpoint::V6(loopback, 4001));
  const auto bound = pp::adp::IpEndpoint::V4(192, 168, 0, 7, 4001);
  EXPECT_EQ(UdpSocketProbeTarget(bound), bound);
}

} // namespace
} // namespace pp::mesh
