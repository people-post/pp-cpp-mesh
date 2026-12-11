#include "mesh/host/DeviceTrafficPolicy.h"
#include "mesh/host/MeshHost.h"
#include "mesh/host/MeshHostInternal.h"
#include "amp/link/AmpStack.h"
#include "crypto/MlDsa.h"

#include <gtest/gtest.h>

#include <chrono>
#include <thread>

namespace pp::mesh {
namespace {

using pp::amp::TrafficClass;
using pp::amp::TrafficPolicy;

/** The classes `policy` lets go, by name, for the table below. */
std::string Goes(const TrafficPolicy& policy) {
  std::string out;
  for (const TrafficClass cls :
       {TrafficClass::Control, TrafficClass::Audio, TrafficClass::Interactive, TrafficClass::LiveVideo,
        TrafficClass::Messages, TrafficClass::ForegroundTransfer, TrafficClass::Forwarded, TrafficClass::Background}) {
    if (!policy.Holds(cls)) {
      out += out.empty() ? "" : " ";
      out += pp::amp::TrafficClassName(cls);
    }
  }
  return out;
}

// pp-specs traffic-classes TC013 as amended 2026-12-10, row by row (DESIGN § 15's table).
TEST(DeviceTrafficPolicyTest, EachConditionHoldsWhatTheTableSays) {
  const std::string all = "control audio interactive live_video messages foreground_transfer forwarded background";
  const std::string all_but_background = "control audio interactive live_video messages foreground_transfer forwarded";
  EXPECT_EQ(Goes(DecideDeviceTrafficPolicy({})), all) << "the foreground, unmetered, not in low-power mode";
  EXPECT_EQ(Goes(DecideDeviceTrafficPolicy({.metered = true})), all_but_background);
  EXPECT_EQ(Goes(DecideDeviceTrafficPolicy({.low_power = true})), all_but_background);
  EXPECT_EQ(Goes(DecideDeviceTrafficPolicy({.background = true, .stay_connected = true})), all_but_background)
      << "staying connected counts as the foreground, Background held";
  // In the background transfers, relaying and Background wait; a call's classes are never held (they carry traffic only
  // while a call runs: with none, only Control and Messages go out).
  const std::string background = "control audio interactive live_video messages";
  EXPECT_EQ(Goes(DecideDeviceTrafficPolicy({.background = true})), background);
  EXPECT_EQ(Goes(DecideDeviceTrafficPolicy({.metered = true, .background = true})), background);
  EXPECT_EQ(DescribeDeviceConditions({}), "-");
  EXPECT_EQ(DescribeDeviceConditions({.metered = true, .background = true}), "metered background");
}

// The host keeps the conditions told before Amp ran and applies them when it starts; a change after reaches Amp.
TEST(DeviceTrafficPolicyTest, TheHostAppliesItsConditionsToAmpBeforeAndAfterStart) {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(keys);
  MeshHost host{MeshExecutors{}, MetricsRegistry::Global()};
  host.SetDeviceConditions({.metered = true});
  MeshHostConfig config;
  config.mesh_enabled = true;
  config.host.device_ml_dsa_private_key = std::move(keys->secret_key);
  config.host.device_ml_dsa_public_key = std::move(keys->public_key);
  ASSERT_TRUE(host.Start(config).isOk());
  pp::amp::AmpRuntime& runtime = MeshHostInternal::Amp(host)->Runtime();
  const auto holds = [&runtime](const TrafficClass cls) {
    for (int i = 0; i < 200; ++i) { // posted to the io lane
      if (runtime.TrafficPolicyNow().Holds(cls)) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
  };
  EXPECT_TRUE(holds(TrafficClass::Background)) << "told before the start";
  EXPECT_FALSE(runtime.TrafficPolicyNow().Holds(TrafficClass::Messages));
  host.SetDeviceConditions({.background = true});
  EXPECT_TRUE(holds(TrafficClass::Forwarded)) << "a change after it";
  EXPECT_TRUE(runtime.TransferBudget(TrafficClass::ForegroundTransfer).paused);
  EXPECT_EQ(host.DeviceConditions(), (MeshDeviceConditions{.background = true}));
  host.Stop();
}

} // namespace
} // namespace pp::mesh
